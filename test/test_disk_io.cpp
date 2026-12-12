/*

Copyright (c) 2024, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <algorithm>
#include <iostream>
#include <thread>
#include <chrono>
#include <cstdint>
#include <cstring> // for std::memcmp
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include "libtorrent/config.hpp"
#ifdef TORRENT_LINUX
#include <csignal>
#include <fcntl.h>
#endif
#include <memory>
#include <string> // for std::to_string
#include <vector>
#include "test.hpp"
#include "disk_io_test.hpp"
#include "setup_transfer.hpp"
#include "test_utils.hpp"
#include "libtorrent/disk_interface.hpp"
#include "libtorrent/disk_observer.hpp"
#include "libtorrent/session_params.hpp" // for disk_io_constructor_type
#include "libtorrent/settings_pack.hpp" // for default_settings
#include "libtorrent/flags.hpp"
#include "libtorrent/storage_defs.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/performance_counters.hpp"
#include "libtorrent/file_storage.hpp"
#include "libtorrent/aux_/vector.hpp"
#include "libtorrent/aux_/time.hpp"
#include "libtorrent/aux_/scope_end.hpp"
#include "libtorrent/sha1_hash.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/aux_/pread_disk_job.hpp"
#include "libtorrent/aux_/pread_storage.hpp"
#include "libtorrent/aux_/file_pool.hpp"
#include "libtorrent/aux_/storage_utils.hpp"
#include "libtorrent/aux_/disk_device_scheduler.hpp"
#include "libtorrent/aux_/path.hpp"
#ifdef TORRENT_LINUX
#include "libtorrent/aux_/file_descriptor.hpp"
#endif

using namespace std::chrono_literals;

using disk_test_mode_t = lt::flags::bitfield_flag<std::uint32_t, struct disk_test_mode_tag>;

namespace test_mode {
	using lt::operator ""_bit;
constexpr disk_test_mode_t v1 = 0_bit;
constexpr disk_test_mode_t v2 = 1_bit;
}

namespace {

struct counting_disk_observer final : lt::disk_observer
{
	void on_disk() override { ++calls; }
	int calls = 0;
};

}

// Create a storage for the already-populated `fs` on `disk`. `fs` must outlive
// the returned handle (the storage keeps a reference to it); renamed_files and
// priorities are copied into the storage, so the helper can own them.
static lt::storage_holder add_test_torrent(lt::disk_interface& disk,
	lt::file_storage const& fs,
	char const* const save_path,
	bool const v1,
	bool const v2)
{
	lt::aux::vector<lt::download_priority_t, lt::file_index_t> priorities;
	lt::renamed_files rf;
	lt::storage_params const params{
		fs,
		rf,
		save_path,
		{},
		lt::storage_mode_t::storage_mode_sparse,
		priorities,
		lt::sha1_hash{},
		v1,
		v2,
	};
	return disk.new_torrent(params, std::shared_ptr<void>());
}

#ifdef TORRENT_SIMULATE_SLOW_WRITE
// a storage must be stopped before it's removed, to wait for any opportunistic
// hashing of its pieces to finish
static void stop_test_torrent(
	lt::disk_interface& disk, lt::io_context& ios, lt::storage_holder const& storage)
{
	bool stopped = false;
	disk.async_stop_torrent(storage, [&] {
		stopped = true;
		ios.stop();
	});
	disk.submit_jobs();
	ios.restart();
	ios.run_for(10s);
	ios.restart();
	TEST_CHECK(stopped);
}
#endif

static void disk_io_test_suite_impl(lt::disk_io_constructor_type disk_io,
	disk_test_mode_t const flags,
	int const piece_size,
	int const num_files,
	int const hasher_threads,
	int const disk_threads,
	bool const raise_fence,
	bool const stacked_fence,
	lt::settings_pack sett)
{
	lt::io_context ios;
	lt::counters cnt;
	sett.set_int(lt::settings_pack::hashing_threads, hasher_threads);
	sett.set_int(lt::settings_pack::aio_threads, disk_threads);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	std::cout << "disk_io_test_suite: "
		<< ((flags & test_mode::v1) ? "v1 " : "")
		<< ((flags & test_mode::v2) ? "v2 " : "")
		<< " disk-threads: " << disk_threads
		<< " hasher_threads: " << hasher_threads
		<< " num-files: " << num_files
		<< " piece_size: " << piece_size
		<< std::endl;

	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	std::int64_t total_size = 0;
	for (int i = 0; i < num_files; ++i)
	{
		int const file_size = piece_size * 2 + i * 11;
		total_size += file_size;
		fs.add_file("test-torrent/file-" + std::to_string(i), file_size, {});
	}
	fs.set_num_pieces(int((total_size + piece_size - 1) / piece_size));

	lt::storage_holder storage = add_test_torrent(*disk_thread,
		fs,
		"test_torrent_store",
		bool(flags & test_mode::v1),
		bool(flags & test_mode::v2));

	int blocks_written = 0;
	int expect_written = 0;
	int hashes_done = 0;
	int expect_hashes = 0;
	int clears_done = 0;
	int expect_clears = 0;
	bool const need_v1 = bool(flags & test_mode::v1);
	bool const need_v2 = bool(flags & test_mode::v2);
	int const block_size = std::min(lt::default_block_size, piece_size);
	for (lt::piece_index_t p : fs.piece_range())
	{
		int const len = need_v1 ? fs.piece_size(p) : fs.piece_size2(p);
		std::vector<char> const buffer = generate_piece(p, len);

		// Raise a per-storage fence right before this piece's writes. Clearing
		// p while it is still empty is a no-op clear, but it raises the fence,
		// so the writes (and the hash) below are queued behind it and only
		// inserted/run when the clear lowers it. If the fence machinery ran the
		// hash before the queued writes landed in the cache, the hash would not
		// match. We deliberately don't submit_jobs() until the whole piece is
		// queued, so the fence stays up across all of p's writes.
		if (raise_fence || stacked_fence)
		{
			disk_thread->async_clear_piece(
				storage, p, [&clears_done](lt::piece_index_t) { ++clears_done; });
			++expect_clears;
		}
		for (int block = 0; block < len; block += block_size)
		{
			int const write_size = std::min(block_size, len - block);
			bool const last_block = (block + block_size >= len);
			lt::disk_job_flags_t const disk_flags = last_block
				? lt::disk_interface::flush_piece
				: lt::disk_job_flags_t{};
			disk_thread->async_write(storage
				, lt::peer_request{p, block, write_size}
				, buffer.data() + block
				, std::shared_ptr<lt::disk_observer>()
				, [&](lt::storage_error const& e) {
					if (e.ec) {
						std::cout << "ERROR: failed to write block (p: " << p
							<< " b: " << block
							<< " s: " << write_size
							<< "): (" << e.ec.value()
							<< ") " << e.ec.message() << std::endl;
							std::abort();
					}
					++blocks_written;
				}
				, disk_flags);
			++expect_written;

			// stacked-fence regression: right after this piece's first block,
			// raise a SECOND fence (a no-op clear on the next, still-empty piece)
			// before the rest of the piece is written. While both fences are up,
			// lowering the first reposts this partial piece's first block into the
			// cache ahead of the second (still-raised) fence. Nothing would flush
			// that partial piece, so before the fix the second fence waited on it
			// forever; the re-armed fence flush keeps it moving.
			if (stacked_fence && block == 0 && !last_block
				&& static_cast<int>(p) + 1 < fs.num_pieces())
			{
				lt::piece_index_t const next{static_cast<int>(p) + 1};
				disk_thread->async_clear_piece(
					storage, next, [&clears_done](lt::piece_index_t) { ++clears_done; });
				++expect_clears;
			}

			if (last_block)
			{
				// Issuing async_hash after a full piece is written ensures the
				// disk cache flushes the blocks (flush only happens once hashing
				// completes).
				int const blocks_in_piece = (len + block_size - 1) / block_size;
				auto v2_hashes = need_v2
					? std::make_shared<std::vector<lt::sha256_hash>>(std::size_t(blocks_in_piece))
					: std::make_shared<std::vector<lt::sha256_hash>>();
				lt::disk_job_flags_t const hash_flags = need_v1
					? lt::disk_interface::v1_hash
					: lt::disk_job_flags_t{};
				// expected hashes computed from the same generate_piece data.
				// v2 pieces don't span file boundaries, so v2 hashes only cover
				// the v2 portion (up to piece_size2) of the block buffer.
				std::vector<lt::sha256_hash> expected_v2;
				lt::sha1_hash expected_v1;
				if (need_v2)
				{
					expected_v2.resize(std::size_t(blocks_in_piece));
					int const v2_blocks = fs.blocks_in_piece2(p);
					int const v2_size = fs.piece_size2(p);
					for (int b = 0; b < v2_blocks; ++b)
					{
						int const off = b * block_size;
						int const bsize = std::min(block_size, v2_size - off);
						lt::hasher256 hh;
						hh.update({buffer.data() + off, bsize});
						expected_v2[std::size_t(b)] = hh.final();
					}
				}
				if (need_v1)
				{
					lt::hasher hh;
					hh.update({buffer.data(), len});
					expected_v1 = hh.final();
				}

				disk_thread->async_hash(storage,
					p,
					lt::span<lt::sha256_hash>(*v2_hashes),
					hash_flags | lt::disk_interface::flush_piece,
					[&hashes_done,
						p,
						v2_hashes,
						need_v1,
						need_v2,
						hash_expected_v2 = std::move(expected_v2),
						expected_v1](lt::piece_index_t,
						lt::sha1_hash const& v1_hash,
						lt::storage_error const& e) {
						if (e.ec)
						{
							std::cout << "ERROR: failed to hash piece (p: " << p
								<< "): (" << e.ec.value()
								<< ") " << e.ec.message() << std::endl;
							std::abort();
						}
						if (need_v2)
						{
							TEST_EQUAL(v2_hashes->size(), hash_expected_v2.size());
							for (std::size_t i = 0; i < hash_expected_v2.size(); ++i)
								TEST_CHECK((*v2_hashes)[i] == hash_expected_v2[i]);
						}
						if (need_v1)
							TEST_CHECK(v1_hash == expected_v1);
						++hashes_done;
					});
				++expect_hashes;
			}

			disk_thread->submit_jobs();
		}
	}

	auto const start_time = lt::aux::time_now();
#ifdef TORRENT_SIMULATE_SLOW_HASH
	auto const timeout = lt::seconds(30);
#else
	auto const timeout = lt::seconds(20);
#endif
	while (blocks_written < expect_written || hashes_done < expect_hashes
		|| clears_done < expect_clears)
	{
		// each disk/hasher worker thread holds an executor_work_guard on `ios`
		// for its entire lifetime (see disk_io_thread_pool.cpp), so run_for()
		// can never observe "no more work" and always blocks for the full
		// requested duration -- regardless of how quickly the job completes.
		// Poll with a short slice so completion is noticed promptly instead
		// of paying a flat per-wait tax.
		ios.run_for(5ms);
		std::cout << "blocks_written: " << blocks_written << "/" << expect_written
				  << " hashes_done: " << hashes_done << "/" << expect_hashes
				  << " clears_done: " << clears_done << "/" << expect_clears << std::endl;

		if (lt::aux::time_now() - start_time > timeout)
		{
			TEST_ERROR("timeout");
			break;
		}
	}

	TEST_EQUAL(blocks_written, expect_written);
	TEST_EQUAL(hashes_done, expect_hashes);
	TEST_EQUAL(clears_done, expect_clears);
}

static void disk_io_test_suite(lt::disk_io_constructor_type disk_io,
	int const num_files,
	bool const raise_fence = false,
	bool const stacked_fence = false,
	lt::settings_pack const& sett = lt::default_settings())
{
	for (disk_test_mode_t flags : {test_mode::v1, test_mode::v2, test_mode::v1 | test_mode::v2})
	{
		for (int hasher_threads : {0, 2})
		{
			for (int disk_threads : {0, 2})
			{
				for (int piece_size : {300, 0x8000})
				{
					disk_io_test_suite_impl(disk_io,
						flags,
						piece_size,
						num_files,
						hasher_threads,
						disk_threads,
						raise_fence,
						stacked_fence,
						sett);
				}
			}
		}
	}
}

// Verify that async_hash2 returns the correct SHA-256 for a block that has
// been written but is still sitting in the disk cache (for pread_disk_io) /
// store buffer (for mmap_disk_io). With aio_threads=0 there is no thread to
// flush the cache to disk. In this state any hash2 implementation that falls
// through to a disk read would read zeros (the block has not been written to
// disk yet) and produce a wrong hash. With `pad`, file-0 is followed by a pad
// file, so in a hybrid torrent the block at its end is written with more bytes
// than its v2 hash covers.
static void hash2_before_flush_impl(lt::disk_io_constructor_type disk_io,
	disk_test_mode_t const flags,
	int const piece_size,
	bool const pad)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	sett.set_int(lt::settings_pack::aio_threads, 0);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	std::cout << "hash2_before_flush: " << ((flags & test_mode::v1) ? "v1 " : "")
			  << ((flags & test_mode::v2) ? "v2 " : "") << " piece_size: " << piece_size
			  << (pad ? " pad" : "") << std::endl;

	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	int const file_size = piece_size * 3 + 17;
	fs.add_file("hash2_before_flush_torrent/file-0", file_size, {});
	if (pad)
	{
		int const pad_size = piece_size - 17;
		fs.add_file("hash2_before_flush_torrent/.pad/" + std::to_string(pad_size),
			pad_size,
			lt::file_storage::flag_pad_file);
		fs.add_file("hash2_before_flush_torrent/file-1", piece_size, {});
	}
	fs.set_num_pieces(int((fs.total_size() + piece_size - 1) / piece_size));

	lt::storage_holder storage = add_test_torrent(*disk_thread,
		fs,
		"hash2_before_flush_store",
		bool(flags & test_mode::v1),
		bool(flags & test_mode::v2));

	int const block_size = std::min(lt::default_block_size, piece_size);
	bool const need_v1 = bool(flags & test_mode::v1);

	// only counts hash2 callbacks: write callbacks won't fire here because
	// nothing flushes the cache to disk.
	int hashes_done = 0;
	int hashes_expected = 0;
	bool any_mismatch = false;

	for (lt::piece_index_t p : fs.piece_range())
	{
		int const piece_size_v2 = fs.piece_size2(p);
		int const len = need_v1 ? fs.piece_size(p) : piece_size_v2;
		auto buffer = std::make_shared<std::vector<char>>(generate_piece(p, len));
		for (int off = 0; off < len; off += block_size)
		{
			int const write_size = std::min(block_size, len - off);
			disk_thread->async_write(
				storage,
				lt::peer_request{p, off, write_size},
				buffer->data() + off,
				std::shared_ptr<lt::disk_observer>(),
				[buffer](lt::storage_error const&) {
					// hold the buffer alive while a write is outstanding;
					// no other action needed
				},
				lt::disk_job_flags_t{});

			// only verify blocks inside the v2 piece (v2 pieces don't cross
			// file boundaries, so v1 padding past piece_size2 is not covered).
			if (off >= piece_size_v2) continue;

			int const v2_size = std::min(block_size, piece_size_v2 - off);
			lt::hasher256 hh;
			hh.update({buffer->data() + off, v2_size});
			lt::sha256_hash const expected = hh.final();

			// pread_disk_io hashes v2 blocks as they are written, and the first
			// async_hash2() of a block takes that hash. The second call misses
			// it and hashes the block from the cache.
			for (int i = 0; i < 2; ++i)
			{
				disk_thread->async_hash2(storage,
					p,
					off,
					lt::disk_job_flags_t{},
					[&hashes_done, &any_mismatch, expected, p, off](lt::piece_index_t,
						lt::sha256_hash const& hash,
						lt::storage_error const& e) {
						if (e.ec)
						{
							std::cout << "ERROR: failed to hash2 (p: " << p << " off: " << off
									  << "): (" << e.ec.value() << ") " << e.ec.message()
									  << std::endl;
							std::abort();
						}
						if (hash != expected)
						{
							std::cout << "MISMATCH at piece " << p << " offset " << off
									  << ": expected " << expected << " got " << hash << std::endl;
							any_mismatch = true;
						}
						++hashes_done;
					});
				++hashes_expected;
			}

			disk_thread->submit_jobs();
		}
	}

	// also drain any cached blocks so the disk_io destructor's m_cache.size()
	// == 0 assert is happy. clear_piece aborts the queued write jobs (their
	// callbacks fire with cancel) and drops the cached buffers. The hash2
	// results were computed inline above, so issuing the clears now does not
	// affect the values the hash2 callbacks will deliver.
	int cleared = 0;
	int const num_pieces = static_cast<int>(fs.num_pieces());
	for (lt::piece_index_t p : fs.piece_range())
	{
		disk_thread->async_clear_piece(storage, p, [&cleared](lt::piece_index_t) { ++cleared; });
	}
	disk_thread->submit_jobs();

	auto const start_time = lt::aux::time_now();
	auto const timeout = lt::seconds(20);
	while (hashes_done < hashes_expected || cleared < num_pieces)
	{
		// see disk_io_test_suite_impl for why this polls with a short slice
		// instead of run_for(1s): a live worker thread's executor_work_guard
		// stops run_for() from ever returning early.
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > timeout)
		{
			TEST_ERROR("timeout");
			break;
		}
	}

	TEST_EQUAL(hashes_done, hashes_expected);
	TEST_EQUAL(cleared, num_pieces);
	TEST_CHECK(!any_mismatch);
}

static void hash2_before_flush_suite(lt::disk_io_constructor_type disk_io)
{
	for (disk_test_mode_t flags : {test_mode::v2, test_mode::v1 | test_mode::v2})
	{
		for (int piece_size : {0x4000, 0x8000})
		{
			for (bool const pad : {false, true})
				hash2_before_flush_impl(disk_io, flags, piece_size, pad);
		}
	}
}

enum class read_case
{
	cache_miss, // neither block cached; the read is served from disk
	cache_hit, // both blocks cached; the read is served from the cache
	partial, // block 0 cached, block 1 on disk; served as a partial_read
	partial_fence // block 0 cached, block 1 queued behind a fence
};

// Exercises unaligned reads that cross a block boundary in pread_disk_io, in
// four cache states (read_case). The disk is seeded (phase 1) with bytes that
// differ from the cache content (phase 2, bit-inverted), so a read returns the
// expected bytes only when served from the intended place. Each block of the
// crossing read is verified against its own source (cache or disk), so the
// partial cases check the two halves are stitched together correctly.
//
// partial is the case prepare_read() turns into a partial_read: block 0 is in the
// cache and block 1 is only on disk, so the cached half is copied and the missing
// half is read from disk.
//
// partial_fence adds a storage fence: block 0 is cached and block 1 is a write
// queued behind the fence. The read is posted while the fence is up, so it is
// parked behind block 1's write. When the fence lowers, block 1's write is
// reposted into the cache ahead of the read, and prepare_read() (re-run on the
// unblocked read) must reflect it -- this is the ordering invariant a read
// resumed from a fence must observe writes resumed ahead of it.
static void unaligned_cross_block_read_impl(
	lt::disk_io_constructor_type disk_io, int const piece_size, read_case const rc)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	sett.set_int(lt::settings_pack::aio_threads, 2);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const block_size = std::min(lt::default_block_size, piece_size);
	TEST_CHECK(piece_size >= 2 * block_size);

	std::cout << "unaligned_cross_block_read: piece_size: " << piece_size << " case: " << int(rc)
			  << std::endl;

	int const num_test_pieces = 8;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	// one extra, never-written piece to raise a no-op storage fence on.
	int const file_size = piece_size * (num_test_pieces + 1);
	fs.add_file("unaligned_read_torrent/file-0", file_size, {});
	fs.set_num_pieces(int((file_size + piece_size - 1) / piece_size));

	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "unaligned_read_store", true /*v1*/, false /*v2*/);

	lt::piece_index_t const fence_piece{num_test_pieces};

	auto const drive = [&ios](auto cond, char const* what) {
		auto const start = lt::aux::time_now();
		while (cond())
		{
			// see disk_io_test_suite_impl for why this polls with a short
			// slice instead of run_for(1s): a live worker thread's
			// executor_work_guard stops run_for() from ever returning early.
			ios.run_for(5ms);
			if (lt::aux::time_now() - start > 20s)
			{
				TEST_ERROR(what);
				break;
			}
		}
	};

	// phase 1: write each test piece fully and flush it to disk, so the disk
	// holds the correct bytes as a fallback.
	int hashes_done = 0;
	int hashes_expected = 0;
	int p1_writes_done = 0;
	int p1_writes_expected = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		if (p == fence_piece) continue;
		int const len = fs.piece_size(p);
		// async_write copies the buffer synchronously, so a local outlives the call.
		std::vector<char> const buffer = generate_piece(p, len);
		for (int off = 0; off < len; off += block_size)
		{
			int const ws = std::min(block_size, len - off);
			disk_thread->async_write(
				storage,
				lt::peer_request{p, off, ws},
				buffer.data() + off,
				std::shared_ptr<lt::disk_observer>(),
				[&p1_writes_done](lt::storage_error const& e) {
					TEST_CHECK(!e.ec);
					++p1_writes_done;
				},
				lt::disk_job_flags_t{});
			++p1_writes_expected;
		}
		disk_thread->async_hash(storage,
			p,
			lt::span<lt::sha256_hash>{},
			lt::disk_interface::v1_hash | lt::disk_interface::flush_piece,
			[&hashes_done](lt::piece_index_t, lt::sha1_hash const&, lt::storage_error const& e) {
				TEST_CHECK(!e.ec);
				++hashes_done;
			});
		++hashes_expected;
		disk_thread->submit_jobs();
	}
	drive([&] { return hashes_done < hashes_expected; }, "timeout (phase 1)");
	// wait until every phase-1 block is on disk (write callback fires after pwrite).
	drive([&] { return p1_writes_done < p1_writes_expected; }, "timeout (phase 1 writes)");
	// clear phase-1 cache entries before phase 2 writes to the same pieces.
	// with hashing_threads=0, async_hash's fast path sets piece_hash_returned_flag
	// without flushing; the flag stays in the cache until the generic thread evicts
	// the entry, which may not happen before phase 2's insert() hits the assert.
	int p1_clears_done = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		if (p == fence_piece) continue;
		disk_thread->async_clear_piece(
			storage, p, [&p1_clears_done](lt::piece_index_t) { ++p1_clears_done; });
	}
	disk_thread->submit_jobs();
	drive([&] { return p1_clears_done < num_test_pieces; }, "timeout (inter-phase drain)");

	// phase 2: put each piece's cache into the state under test, then issue an
	// unaligned read crossing the block 0/block 1 boundary and verify the bytes.
	// For partial_fence, whether an iteration actually parks the read behind the
	// fence is timing dependent, so iterate several pieces to reliably hit the
	// path.
	int reads_done = 0;
	int reads_expected = 0;
	int clears_done = 0;
	int clears_expected = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		if (p == fence_piece) continue;
		int const len = fs.piece_size(p);
		// async_write copies the buffer synchronously (even when the write is
		// queued behind a fence), so these locals don't need to outlive the call.
		std::vector<char> const disk_bytes = generate_piece(p, len);
		// bit-invert so cached blocks differ from the phase 1 bytes on disk.
		std::vector<char> cache_bytes = disk_bytes;
		for (char& c : cache_bytes)
			c = char(~c);

		// block 0 is cached in every case except cache_miss. block 1 is cached
		// only when both blocks are (cache_hit) or it is the write queued behind
		// the fence (partial_fence); for partial it stays on disk so the read
		// becomes a partial_read.
		bool const block0_cached = (rc != read_case::cache_miss);
		bool const block1_cached = (rc == read_case::cache_hit || rc == read_case::partial_fence);

		if (block0_cached)
			// block 0 -> cache (inserted synchronously). For partial_fence this is
			// also the outstanding write that keeps the fence up below.
			disk_thread->async_write(
				storage,
				lt::peer_request{p, 0, block_size},
				cache_bytes.data(),
				std::shared_ptr<lt::disk_observer>(),
				[](lt::storage_error const&) {},
				lt::disk_job_flags_t{});

		if (rc == read_case::partial_fence)
		{
			// raise a storage fence; block 0's write is outstanding so it stays up
			disk_thread->async_clear_piece(
				storage, fence_piece, [&clears_done](lt::piece_index_t) { ++clears_done; });
			++clears_expected;
		}

		if (block1_cached)
			// block 1 -> cache directly (cache_hit) or queued behind the fence
			// (partial_fence, where its write is reposted into the cache when the
			// fence lowers, ahead of the parked read)
			disk_thread->async_write(
				storage,
				lt::peer_request{p, block_size, block_size},
				cache_bytes.data() + block_size,
				std::shared_ptr<lt::disk_observer>(),
				[](lt::storage_error const&) {},
				lt::disk_job_flags_t{});

		// unaligned read [start, start + block_size) spans block 0 and block 1.
		// Each half is verified against its own source: a cached block reads back
		// the inverted bytes, a disk-only block the phase 1 bytes.
		int const start = block_size / 2;
		int const length = block_size;
		std::vector<char> expected(static_cast<std::size_t>(length));
		for (int i = 0; i < length; ++i)
		{
			int const off = start + i;
			bool const from_cache = (off < block_size) ? block0_cached : block1_cached;
			expected[std::size_t(i)] = (from_cache ? cache_bytes : disk_bytes)[std::size_t(off)];
		}
		disk_thread->async_read(storage,
			lt::peer_request{p, start, length},
			[&reads_done, read_expected = std::move(expected)](
				lt::disk_buffer_holder b, lt::storage_error const& e) {
				TEST_CHECK(!e.ec);
				TEST_CHECK(std::memcmp(b.data(), read_expected.data(), read_expected.size()) == 0);
				++reads_done;
			});
		++reads_expected;
		disk_thread->submit_jobs();
	}
	drive([&] { return reads_done < reads_expected || clears_done < clears_expected; },
		"timeout (phase 2)");

	TEST_EQUAL(reads_done, reads_expected);

	// drain the cached blocks so the destructor's empty-cache assert holds
	int drained = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		if (p == fence_piece) continue;
		disk_thread->async_clear_piece(storage, p, [&drained](lt::piece_index_t) { ++drained; });
	}
	disk_thread->submit_jobs();
	drive([&] { return drained < num_test_pieces; }, "timeout (drain)");
}

// In a v2 torrent the last piece of a file is short, and so is its last block.
// Peers may request the pad space following the file, which must read as zeros
// also while the piece is in the disk cache (pread_disk_io) or store buffer
// (mmap_disk_io), which only hold the short piece. With aio_threads=0,
// pread_disk_io has no thread to flush the cache, but mmap_disk_io executes
// writes immediately, so it only keeps them in the store buffer with a thread.
static void read_pad_space_impl(lt::disk_io_constructor_type disk_io, int const disk_threads)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	sett.set_int(lt::settings_pack::aio_threads, disk_threads);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);

	int const block_size = lt::default_block_size;
	int const piece_size = 4 * block_size;
	int const file_size = block_size + 17;

	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("read_pad_space_torrent/file-0", file_size, {});
	fs.add_file("read_pad_space_torrent/.pad/" + std::to_string(piece_size - file_size),
		piece_size - file_size,
		lt::file_storage::flag_pad_file);
	fs.add_file("read_pad_space_torrent/file-1", piece_size, {});
	fs.set_num_pieces(2);

	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "read_pad_space_store", false /*v1*/, true /*v2*/);

	auto const drive = [&ios](auto cond, char const* what) {
		auto const start = lt::aux::time_now();
		while (cond())
		{
			// without a disk thread holding an executor_work_guard, the
			// io_context stops every time it runs out of work
			ios.restart();
			ios.run_for(5ms);
			if (lt::aux::time_now() - start > 20s)
			{
				TEST_ERROR(what);
				break;
			}
		}
	};

	auto const write_piece = [&](lt::piece_index_t const p) {
		// async_write() copies the buffer, so it need not outlive the call
		std::vector<char> buffer = generate_piece(p, fs.piece_size2(p));
		for (int off = 0; off < int(buffer.size()); off += block_size)
		{
			disk_thread->async_write(
				storage,
				lt::peer_request{p, off, std::min(block_size, int(buffer.size()) - off)},
				buffer.data() + off,
				std::shared_ptr<lt::disk_observer>(),
				[](lt::storage_error const&) {},
				lt::disk_job_flags_t{});
		}
		return buffer;
	};

	int cleared = 0;
	auto const clear_piece = [&](lt::piece_index_t const p) {
		int const expect = cleared + 1;
		disk_thread->async_clear_piece(storage, p, [&cleared](lt::piece_index_t) { ++cleared; });
		disk_thread->submit_jobs();
		drive([&] { return cleared < expect; }, "timeout (clear)");
	};

	// make the pad space of the short block not read as zeros by chance
	write_piece(lt::piece_index_t{1});
	clear_piece(lt::piece_index_t{1});

	lt::piece_index_t const piece{0};
	std::vector<char> expected = write_piece(piece);
	expected.resize(std::size_t(piece_size), 0);

	int reads_done = 0;
	int reads_expected = 0;
	for (int const start : {
			 block_size / 2, // the full block and the short block
			 block_size, // the short block
			 block_size + 8, // the short block and the one following it
			 block_size + 17, // starts at the end of the file
			 2 * block_size, // past the last block of the piece
			 2 * block_size + 8,
			 3 * block_size,
		 })
	{
		disk_thread->async_read(storage,
			lt::peer_request{piece, start, block_size},
			[&, start](lt::disk_buffer_holder b, lt::storage_error const& e) {
				TEST_CHECK(!e.ec);
				char const* const want = expected.data() + start;
				TEST_CHECK(std::memcmp(b.data(), want, std::size_t(block_size)) == 0);
				++reads_done;
			});
		++reads_expected;
	}
	disk_thread->submit_jobs();
	drive([&] { return reads_done < reads_expected; }, "timeout (read)");
	TEST_EQUAL(reads_done, reads_expected);

	// drain the cached blocks so the destructor's empty-cache assert holds
	clear_piece(piece);

	disk_thread->abort(true);
}

#ifdef TORRENT_SIMULATE_SLOW_WRITE
// Regression test for a self-deadlock in pread_disk_io. When an
// async_clear_piece arrives while its piece is mid-flush, the clear is parked
// on the cached_piece_entry and dispatched from inside
// disk_cache::flush_piece_impl with the cache mutex held. pread_disk_io's
// clear-piece callback re-enters the cache (clear_piece_jobs ->
// add_completed_jobs -> schedule_flush -> disk_cache::flush_request), which
// re-locks that same (non-recursive) mutex and hangs the disk thread.
//
// The race is only deterministic with a widened flush window, so this test is
// only built (and only meaningful) in a simulate-slow=write configuration: the
// 100ms sleep in pread_storage::write keeps flushing_flag set long enough for
// the clear to reliably land mid-flush. Needs >= 2 disk threads -- one holds
// flushing_flag in the slow write while another services the clear-piece fence
// job and parks it.
static void clear_during_flush_impl(
	lt::disk_io_constructor_type disk_io, disk_test_mode_t const flags, int const piece_size)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 2);
	sett.set_int(lt::settings_pack::aio_threads, 2);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	std::cout << "clear_during_flush: " << ((flags & test_mode::v1) ? "v1 " : "")
			  << ((flags & test_mode::v2) ? "v2 " : "") << " piece_size: " << piece_size
			  << std::endl;

	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	int const file_size = piece_size * 4;
	fs.add_file("clear_during_flush_torrent/file-0", file_size, {});
	fs.set_num_pieces(int((file_size + piece_size - 1) / piece_size));

	lt::aux::vector<lt::download_priority_t, lt::file_index_t> priorities;
	std::string const name = "clear_during_flush_store";
	lt::renamed_files rf;
	lt::storage_params params{
		fs,
		rf,
		name,
		{},
		lt::storage_mode_t::storage_mode_sparse,
		priorities,
		lt::sha1_hash{},
		bool(flags & test_mode::v1),
		bool(flags & test_mode::v2),
	};

	lt::storage_holder storage = disk_thread->new_torrent(params, std::shared_ptr<void>());

	bool const need_v1 = bool(flags & test_mode::v1);
	bool const need_v2 = bool(flags & test_mode::v2);
	int const block_size = std::min(lt::default_block_size, piece_size);

	int blocks_written = 0;
	int expect_written = 0;
	int hashes_done = 0;
	int expect_hashes = 0;
	int clears_done = 0;
	int expect_clears = 0;

	for (lt::piece_index_t p : fs.piece_range())
	{
		int const len = need_v1 ? fs.piece_size(p) : fs.piece_size2(p);
		std::vector<char> const buffer = generate_piece(p, len);
		for (int block = 0; block < len; block += block_size)
		{
			int const write_size = std::min(block_size, len - block);
			bool const last_block = (block + block_size >= len);
			lt::disk_job_flags_t const disk_flags =
				last_block ? lt::disk_interface::flush_piece : lt::disk_job_flags_t{};
			disk_thread->async_write(
				storage,
				lt::peer_request{p, block, write_size},
				buffer.data() + block,
				std::shared_ptr<lt::disk_observer>(),
				[&blocks_written](lt::storage_error const&) { ++blocks_written; },
				disk_flags);
			++expect_written;

			if (last_block)
			{
				int const blocks_in_piece = (len + block_size - 1) / block_size;
				auto v2_hashes = need_v2
					? std::make_shared<std::vector<lt::sha256_hash>>(std::size_t(blocks_in_piece))
					: std::make_shared<std::vector<lt::sha256_hash>>();
				lt::disk_job_flags_t const hash_flags =
					(need_v1 ? lt::disk_interface::v1_hash : lt::disk_job_flags_t{})
					| lt::disk_interface::flush_piece;
				disk_thread->async_hash(storage,
					p,
					lt::span<lt::sha256_hash>(*v2_hashes),
					hash_flags,
					[&hashes_done, v2_hashes](lt::piece_index_t,
						lt::sha1_hash const&,
						lt::storage_error const&) { ++hashes_done; });
				++expect_hashes;
			}
		}
		disk_thread->submit_jobs();

		// give a disk thread time to enter the slow flush for this piece, so
		// the clear below is observed while flushing_flag is set and gets
		// parked on the entry (the path that used to deadlock).
		std::this_thread::sleep_for(std::chrono::milliseconds(60));

		disk_thread->async_clear_piece(
			storage, p, [&clears_done](lt::piece_index_t) { ++clears_done; });
		++expect_clears;
		disk_thread->submit_jobs();
	}

	auto const start_time = lt::aux::time_now();
	auto const timeout = lt::seconds(20);
	while (blocks_written < expect_written || hashes_done < expect_hashes
		|| clears_done < expect_clears)
	{
		// see disk_io_test_suite_impl for why this polls with a short slice
		// instead of run_for(1s): a live worker thread's executor_work_guard
		// stops run_for() from ever returning early.
		ios.run_for(5ms);
		std::cout << "blocks_written: " << blocks_written << "/" << expect_written
				  << " hashes_done: " << hashes_done << "/" << expect_hashes
				  << " clears_done: " << clears_done << "/" << expect_clears << std::endl;

		if (lt::aux::time_now() - start_time > timeout)
		{
			TEST_ERROR("timeout (likely deadlock in clear-during-flush path)");
			break;
		}
	}

	TEST_EQUAL(blocks_written, expect_written);
	TEST_EQUAL(hashes_done, expect_hashes);
	TEST_EQUAL(clears_done, expect_clears);
}

static void clear_during_flush_suite(lt::disk_io_constructor_type disk_io)
{
	for (disk_test_mode_t flags : {test_mode::v1, test_mode::v2, test_mode::v1 | test_mode::v2})
	{
		for (int piece_size : {0x4000, 0x8000})
		{
			clear_during_flush_impl(disk_io, flags, piece_size);
		}
	}
}

#endif // TORRENT_SIMULATE_SLOW_WRITE

// Exercises dispatching a deferred clear_piece from inside the cache flush.
// Only deterministic (and only built) under simulate-slow=write; see
// clear_during_flush_impl.
TORRENT_TEST_DISK_IO(test_disk_io_clear_during_flush)
{
#ifdef TORRENT_SIMULATE_SLOW_WRITE
	clear_during_flush_suite(disk_io);
#else
	(void)disk_io;
#endif
}

TORRENT_TEST_DISK_IO(test_disk_io) { disk_io_test_suite(disk_io, 3); }

TORRENT_TEST(disk_device_scheduler)
{
	using scheduler = lt::aux::disk_device_scheduler;
	int const block_size = lt::default_block_size;
	lt::file_storage fs;
	fs.set_piece_length(block_size);
	fs.add_file("torrent/a", block_size + block_size / 2);
	fs.add_file("torrent/b", block_size + block_size / 2);
	fs.set_num_pieces(3);
	lt::storage_index_t const storage{0};
	std::mutex mutex;
	scheduler devices(mutex);
	devices.set_cache_blocks(8);
	auto const mapping = devices.set_storage(storage, fs, {{{"hdd", true}, {"ssd", false}}, {{0}, {1}}, {0, 1}});

	lt::peer_request const a{lt::piece_index_t{0}, 0, block_size};
	lt::peer_request const b{lt::piece_index_t{2}, 0, block_size};
	auto const slow = devices.devices_for(storage, a);
	auto const fast = devices.devices_for(storage, b);
	TEST_EQUAL(slow.size(), 1u);
	TEST_EQUAL(fast.size(), 1u);
	TEST_CHECK(slow != fast);
	auto const spanning = devices.devices_for(storage, lt::peer_request{lt::piece_index_t{1}, 0, block_size});
	TEST_EQUAL(spanning.size(), 2u);
	TEST_EQUAL(devices.thread_limit(1), 2);
	TEST_EQUAL(devices.thread_limit(0), 0);

	// A request that straddles the two files occupies one worker. The
	// pending bytes split at the boundary, and the queue timer stops at dispatch.
	auto const snapshot = [&] { return devices.snapshot("mmap", 1, devices.thread_limit(1), 2,
		8 * block_size, false); };
	lt::aux::disk_job job;
	job.action = lt::aux::job::read{{}, {}, std::uint16_t(block_size), lt::piece_index_t{1}, 0};
	std::function<void(lt::storage_error const&)> callback;
	devices.account_write(storage, {lt::piece_index_t{1}, 0, block_size}, {}, callback, false);
	devices.enqueue(*mapping, job);
	std::this_thread::sleep_for(10ms);
	auto const queued = snapshot();
	TEST_EQUAL(queued.queued_jobs, 1);
	TEST_EQUAL(queued.io_limit, 2);
	TEST_EQUAL(queued.pending_write_bytes, block_size);
	TEST_EQUAL(queued.devices.size(), 2u);
	for (auto const& d : queued.devices)
	{
		TEST_EQUAL(d.queued.reads, 1);
		TEST_CHECK(d.oldest_queued_us >= 9000);
		TEST_EQUAL(d.pending_write_bytes, block_size / 2);
		TEST_EQUAL(d.concurrency_limit, d.id == "hdd" ? 2 : 0);
		TEST_EQUAL(d.hash_limit, d.id == "hdd" ? 1 : 0);
	}
	auto const running = devices.begin_job(*mapping, job, false);
	auto const active = snapshot();
	TEST_EQUAL(active.io_busy, 1);
	TEST_EQUAL(active.queued_jobs, 0);
	TEST_EQUAL(active.total_jobs_started, 1);
	TEST_CHECK(active.total_queue_time_us >= queued.devices.front().oldest_queued_us);
	for (auto const& d : active.devices)
	{
		TEST_EQUAL(d.running.reads, 1);
		TEST_EQUAL(d.oldest_running_kind, "read");
	}
	std::this_thread::sleep_for(10ms);
	devices.end_job(running);
	callback({});
	TEST_EQUAL(snapshot().total_queue_time_us, active.total_queue_time_us);
	devices.enqueue(*mapping, job);
	devices.dequeue(*mapping, job);
	TEST_EQUAL(snapshot().queued_jobs, 0);
	TEST_EQUAL(snapshot().total_jobs_started, 1);

	// Hashing one HDD must leave room for regular I/O and hashes on other disks.
	devices.start(slow, true);
	TEST_CHECK(!devices.can_start(slow, true, 16));
	TEST_CHECK(devices.can_start(slow, false, 16));
	TEST_CHECK(devices.can_start(fast, true, 16));
	devices.start(fast, true);
	TEST_CHECK(devices.can_start(fast, true, 16));
	devices.finish(fast, true);
	devices.finish(slow, true);

	devices.start(slow, false);
	TEST_CHECK(!devices.can_start(slow, false, 2));
	TEST_CHECK(devices.can_start(fast, false, 2));
	devices.start(slow, true);
	TEST_CHECK(!devices.can_start(slow, false, 4));
	TEST_CHECK(devices.can_start(fast, false, 4));
	// A job waiting for both devices reserves them against later jobs in
	// this scan. A job on a third device still has a worker available.
	lt::storage_index_t const other_storage{1};
	devices.set_storage(other_storage, fs, {{{"unclassified", false}}, {{0}}, {}});
	auto const other = devices.devices_for(other_storage, a);
	scheduler::device_set skipped;
	TEST_CHECK(!devices.can_dispatch(spanning, false, 6, skipped));
	TEST_CHECK(!devices.can_dispatch(fast, false, 6, skipped));
	TEST_CHECK(devices.can_dispatch(other, false, 6, skipped));
	devices.start(other, false);
	devices.start(other, false);
	TEST_CHECK(devices.can_start(other, false, 6));
	devices.finish(other, false);
	devices.finish(other, false);
	devices.finish(slow, true);
	skipped.clear();
	TEST_CHECK(devices.can_dispatch(spanning, false, 6, skipped));
	devices.remove_storage(other_storage);
	devices.finish(slow, false);

	auto const observer = std::make_shared<counting_disk_observer>();
	std::vector<std::function<void(lt::storage_error const&)>> writes(7);
	for (int i = 0; i < 6; ++i)
		TEST_EQUAL(devices.account_write(storage, a, i == 5 ? observer : nullptr, writes[std::size_t(i)], false), i == 5);
	TEST_CHECK(!devices.account_write(storage, b, {}, writes.back(), false));
	TEST_EQUAL(slow.front()->write_blocks, 6);
	TEST_EQUAL(fast.front()->write_blocks, 1);
	TEST_CHECK(snapshot().devices.front().write_limited);
	TEST_CHECK(!snapshot().write_limited);
	writes.back()({});
	TEST_EQUAL(observer->calls, 0);
	for (std::size_t i = 0; i < 3; ++i) writes[i]({});
	TEST_EQUAL(observer->calls, 1);

	// A fence can move or reroute a file while writes are still queued behind it.
	devices.set_storage(storage, fs, {{{"ssd", false}}, {{0}}, {0, 0}});
	TEST_EQUAL(slow.front()->write_blocks, 0);
	TEST_EQUAL(fast.front()->write_blocks, 3);
	for (std::size_t i = 3; i < 6; ++i) writes[i]({});
	TEST_EQUAL(fast.front()->write_blocks, 0);
	TEST_EQUAL(observer->calls, 1);

	// A single file on a spanned volume must reserve both backing disks.
	devices.set_storage(storage, fs, {{{"hdd", true}, {"ssd", false}}, {{0, 1}, {1}}, {0, 1}});
	TEST_CHECK(devices.devices_for(storage, a) == spanning);
	std::function<void(lt::storage_error const&)> complete;
	TEST_CHECK(!devices.account_write(storage, a, {}, complete, false, true));
	TEST_EQUAL(slow.front()->write_blocks, 1);
	TEST_EQUAL(fast.front()->write_blocks, 1);
	complete({});
	lt::aux::file_io_stats(mapping.get(), lt::file_index_t{0}).read(block_size);
	lt::aux::file_io_stats(mapping.get(), lt::file_index_t{1}).read(block_size);
	for (auto const& d : snapshot().devices)
	{
		TEST_EQUAL(d.bytes_read, -1);
		TEST_EQUAL(d.bytes_written, 0);
	}

	// A single HDD still serializes hashes without restricting regular I/O.
	devices.set_storage(storage, fs, {{{"hdd", true}}, {{0}}, {}});
	TEST_EQUAL(snapshot().devices.front().concurrency_limit, 0);
	TEST_EQUAL(snapshot().devices.front().hash_limit, 1);
	devices.start(slow, true);
	TEST_CHECK(!devices.can_start(slow, true, 16));
	devices.start(slow, false);
	TEST_CHECK(devices.can_start(slow, false, 16));
	devices.finish(slow, true);
	TEST_CHECK(devices.can_start(slow, true, 16));
	devices.finish(slow, false);

	// Rename one file while a write crossing the file boundary is queued.
	lt::peer_request const straddling{lt::piece_index_t{1}, 0, block_size};
	complete = {};
	TEST_CHECK(!devices.account_write(storage, straddling, {}, complete, false));
	auto const original = devices.storage_devices(storage);
	devices.enqueue(*mapping, job);
	devices.set_file(storage, lt::file_index_t{1}, {{{"ssd", false}}, {{0}}, {}});
	TEST_CHECK(devices.devices_for(storage, a) == slow);
	TEST_CHECK(devices.devices_for(storage, b) == fast);
	for (auto const& d : snapshot().devices)
	{
		TEST_EQUAL(d.pending_write_bytes, block_size / 2);
		TEST_EQUAL(d.queued.reads, 1);
	}
	TEST_EQUAL(slow.front()->write_blocks, 1);
	TEST_EQUAL(fast.front()->write_blocks, 1);
	devices.set_file(storage, lt::file_index_t{0}, {{{"ssd", false}}, {{0}}, {}});
	TEST_EQUAL(devices.drives(), 1);
	TEST_CHECK(*original == slow);
	TEST_EQUAL(slow.front()->write_blocks, 0);
	TEST_EQUAL(fast.front()->write_blocks, 1);
	auto const remapped = snapshot();
	TEST_EQUAL(remapped.devices.size(), 1u);
	TEST_EQUAL(remapped.devices.front().id, "ssd");
	TEST_EQUAL(remapped.devices.front().queued.reads, 1);
	TEST_EQUAL(remapped.devices.front().pending_write_bytes, block_size);
	devices.dequeue(*mapping, job);
	complete({});
	TEST_EQUAL(fast.front()->write_blocks, 0);

	// With pread's low watermark set, the quota must leave enough work to
	// trigger a flush and release its observer at the low watermark.
	devices.set_storage(storage, fs, {{{"hdd", true}, {"ssd", false}}, {{0}, {1}}, {0, 1}});
	devices.set_cache_blocks(8, 6);
	for (auto& write : writes) write = {};
	for (std::size_t i = 0; i < writes.size(); ++i)
		TEST_EQUAL(devices.account_write(storage, a, observer, writes[i], false), i == 6);
	TEST_CHECK(devices.has_write_pressure());
	writes.front()({});
	TEST_CHECK(!devices.has_write_pressure());
	TEST_EQUAL(observer->calls, 2);
	for (std::size_t i = 1; i < writes.size(); ++i) writes[i]({});

	devices.set_storage(storage, fs, {{{"volume://private@server/file", false, "remote"}}, {{0}}, {}});
	devices.enqueue(*mapping, job);
	devices.remove_storage(storage);
	auto const removed = snapshot();
	TEST_EQUAL(removed.devices.size(), 1u);
	TEST_EQUAL(removed.devices.front().type, "remote");
	TEST_CHECK(removed.devices.front().id.find("private") == std::string::npos);
	TEST_CHECK(removed.devices.front().name.find("server") == std::string::npos);
	devices.dequeue(*mapping, job);
	TEST_CHECK(snapshot().devices.empty());
}

namespace {

// An explicit second volume also lets these cases run against physical disks
// on Windows and macOS. On Linux, tmpfs is normally a separate mount.
std::string create_second_volume_path(std::string const& first)
{
	lt::error_code ec;
	auto const* volume = std::getenv("LIBTORRENT_TEST_SECOND_VOLUME");
#ifdef TORRENT_LINUX
	if (!volume && lt::is_directory("/dev/shm", ec)) volume = "/dev/shm";
#endif
	if (!volume || *volume == '\0')
	{
		std::printf("skipping cross-device disk I/O test: set LIBTORRENT_TEST_SECOND_VOLUME\n");
		return {};
	}

	auto const path = lt::combine_path(volume, lt::filename(first));
	if (!lt::exists(path, ec))
	{
		ec.clear();
		lt::create_directory(path, ec);
		if (!ec) return path;
	}
	TEST_ERROR("could not create the second-volume test directory");
	return {};
}

template <typename Done>
bool wait_for_io(lt::io_context& ios, Done done)
{
	auto const deadline = std::chrono::steady_clock::now() + 5s;
	while (!done() && std::chrono::steady_clock::now() < deadline)
	{
		ios.restart();
		ios.run_for(5ms);
	}
	return done();
}

} // anonymous namespace

TORRENT_TEST_DISK_IO(disk_io_stats)
{
	constexpr int block = lt::default_block_size;
	lt::io_context ios;
	lt::counters cnt;
	auto sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 1);
	sett.set_int(lt::settings_pack::hashing_threads, 2);
	sett.set_int(lt::settings_pack::max_queued_disk_bytes, 4 * block);
	auto disk = disk_io(ios, sett, cnt);
	auto const empty = disk->get_disk_io_stats();
	TEST_CHECK(empty.backend == "Pread/pwrite" || empty.backend == "mmap" || empty.backend == "POSIX");
	TEST_EQUAL(empty.io_configured, 1);
	TEST_EQUAL(empty.io_limit, 1);
	TEST_EQUAL(empty.hash_limit, empty.backend == "POSIX" ? 0 : 2);
	TEST_EQUAL(empty.write_limit_bytes, 4 * block);
	TEST_CHECK(empty.devices.empty());
	TEST_EQUAL(empty.total_jobs_started, 0);
	TEST_EQUAL(empty.total_queue_time_us, 0);

	lt::file_storage fs;
	fs.set_piece_length(2 * block);
	fs.add_file("stats-data", 2 * block + 73);
	fs.set_num_pieces(2);
	lt::renamed_files names;
	lt::aux::vector<lt::download_priority_t, lt::file_index_t> const priorities;
	std::string const path = lt::current_working_directory();
	lt::storage_params params{fs, names, path, {}, lt::storage_mode_sparse, priorities, {}, true, false};
	params.has_initial_check = true;
	lt::piece_index_t const piece{0};
	auto const bytes = generate_piece(piece, 2 * block);
	std::ofstream("stats-data", std::ios::binary).write(bytes.data(), 2 * block);
	int done = 0;
	auto storage = disk->new_torrent(params, {});
	auto const abort = lt::aux::scope_end([&] {
		disk->abort(true);
		ios.restart();
		ios.poll();
	});
	// Workers can pick up work even before submit_jobs(). A merged read
	// still contributes a queue-time sample for each submitted request.
	auto const initial = disk->get_disk_io_stats();
	TEST_EQUAL(initial.devices.size(), 1u);
	if (initial.devices.empty()) return;
	for (int offset : {0, block})
		disk->async_read(storage, {piece, offset, block}, [&](lt::disk_buffer_holder b, lt::storage_error const& e) {
			TEST_CHECK(b && !e);
			++done;
		});
	disk->async_hash(storage, piece, {}, lt::disk_interface::v1_hash,
		[&](lt::piece_index_t, lt::sha1_hash const& hash, lt::storage_error const& e) {
			TEST_CHECK(!e);
			TEST_CHECK(hash == lt::hasher(bytes.data(), 2 * block).final());
			++done;
		});
	disk->submit_jobs();
	auto const idle = [&] {
		auto const s = disk->get_disk_io_stats();
		return s.io_busy == 0 && s.hash_busy == 0 && s.queued_jobs == 0;
	};
	TEST_CHECK(wait_for_io(ios, [&] { return done == 3 && idle(); }));
	auto const read = disk->get_disk_io_stats();
	TEST_EQUAL(read.total_jobs_started, 3);
	TEST_CHECK(read.total_queue_time_us >= 0);
	TEST_EQUAL(read.devices.front().bytes_read, 4 * block);
	TEST_EQUAL(read.devices.front().oldest_queued_us, -1);
	TEST_EQUAL(read.devices.front().oldest_running_us, -1);
	TEST_CHECK(read.devices.front().oldest_running_kind.empty());
	TEST_EQUAL(initial.devices.front().bytes_read, 0);

	disk->async_write(storage, {lt::piece_index_t{1}, 0, 73}, bytes.data(), {},
		[&](lt::storage_error const& e) { TEST_CHECK(!e); ++done; }, lt::disk_interface::flush_piece);
	disk->async_stop_torrent(storage, [&] { ++done; });
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return done == 5 && idle(); }));
	auto const stopped = disk->get_disk_io_stats();
	TEST_EQUAL(stopped.devices.front().bytes_written, 73);
	TEST_EQUAL(stopped.pending_write_bytes, 0);
	TEST_CHECK(!stopped.write_limited);
	storage.reset();
	TEST_CHECK(disk->get_disk_io_stats().devices.empty());
	TEST_EQUAL(disk->get_disk_io_stats().backend, empty.backend);

	// A failed read must release its job, without crediting any bytes.
	lt::error_code ec;
	lt::remove("stats-data", ec);
	TEST_CHECK(!ec);
	storage = disk->new_torrent(params, {});
	disk->async_read(storage, {piece, 0, block}, [&](lt::disk_buffer_holder, lt::storage_error const& e) {
		TEST_CHECK(e);
		++done;
	});
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return done == 6 && idle(); }));
	TEST_EQUAL(disk->get_disk_io_stats().devices.front().bytes_read, 4 * block);

	// A short file fails the request after the first successful read.
	// Only those bytes should be counted.
	std::ofstream("stats-data", std::ios::binary).write(bytes.data(), block / 2);
	disk->async_read(storage, {piece, 0, block}, [&](lt::disk_buffer_holder, lt::storage_error const& e) {
		TEST_CHECK(e);
		++done;
	});
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return done == 7 && idle(); }));
	TEST_EQUAL(disk->get_disk_io_stats().devices.front().bytes_read, 4 * block + block / 2);
}

TORRENT_TEST(pread_stats_cache_hit)
{
	lt::io_context ios;
	lt::counters cnt;
	auto sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 0);
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	constexpr int block = lt::default_block_size;
	sett.set_int(lt::settings_pack::max_queued_disk_bytes, 8 * block);
	auto disk = lt::pread_disk_io_constructor(ios, sett, cnt);
	lt::file_storage fs;
	fs.set_piece_length(2 * block);
	fs.add_file("cached", 2 * block);
	fs.set_num_pieces(1);
	auto storage = add_test_torrent(*disk, fs, ".", true, false);
	lt::peer_request const r{lt::piece_index_t{0}, block, block};
	auto const bytes = generate_piece(r.piece, block);
	bool written = false, read = false, stopped = false;
	auto const abort = lt::aux::scope_end([&] { disk->abort(true); });
	disk->async_write(storage, r, bytes.data(), {}, [&](lt::storage_error const& e) {
		TEST_CHECK(!e);
		written = true;
	});
	auto const pending = disk->get_disk_io_stats();
	TEST_EQUAL(pending.pending_write_bytes, block);
	TEST_EQUAL(pending.devices.front().pending_write_bytes, block);
	TEST_EQUAL(pending.queued_jobs, 0);
	TEST_EQUAL(pending.devices.front().queued.writes, 0);
	TEST_EQUAL(pending.devices.front().bytes_written, 0);
	disk->async_read(storage, r, [&](lt::disk_buffer_holder buf, lt::storage_error const& e) {
		TEST_CHECK(!e && buf && std::memcmp(buf.data(), bytes.data(), block) == 0);
		read = true;
	});
	TEST_CHECK(wait_for_io(ios, [&] { return read; }));
	TEST_EQUAL(disk->get_disk_io_stats().devices.front().bytes_read, 0);
	disk->async_stop_torrent(storage, [&] { stopped = true; });
	TEST_CHECK(wait_for_io(ios, [&] { return written && stopped; }));
	auto const flushed = disk->get_disk_io_stats();
	TEST_EQUAL(flushed.pending_write_bytes, 0);
	TEST_EQUAL(flushed.devices.front().bytes_written, block);
}

TORRENT_TEST_DISK_IO(disk_stats_partfile_export)
{
	constexpr int size = lt::default_block_size;
	auto const root = lt::current_working_directory();
	auto const second = create_second_volume_path(root);
	if (second.empty()) return;
	auto const cleanup = lt::aux::scope_end([&] { lt::error_code ec; remove_all(second, ec); });
	auto const target = lt::combine_path(second, "restored");
	lt::file_storage fs;
	fs.set_piece_length(size);
	fs.add_file("torrent/a", size / 2);
	fs.add_file("torrent/b", size / 2);
	fs.set_num_pieces(1);
	lt::renamed_files names;
	names.rename_file(fs, lt::file_index_t{1}, target);
	lt::aux::vector<lt::download_priority_t, lt::file_index_t> priorities{lt::default_priority, lt::dont_download};
	lt::storage_params params{fs, names, root, {}, lt::storage_mode_sparse, priorities, {}, true, false};
	params.has_initial_check = true;
	lt::piece_index_t const piece{0};
	auto const bytes = generate_piece(piece, size);
	int done = 0;
	lt::io_context ios;
	lt::counters cnt;
	auto sett = lt::default_settings();
	auto disk = disk_io(ios, sett, cnt);
	auto storage = disk->new_torrent(params, {});
	auto const abort = lt::aux::scope_end([&] { disk->abort(true); ios.restart(); ios.poll(); });
	disk->async_check_files(storage, nullptr, {}, [&](lt::status_t, lt::storage_error const& e) {
		TEST_CHECK(!e);
		++done;
	});
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return done == 1; }));
	disk->async_write(storage, {piece, 0, size}, bytes.data(), {}, [&](lt::storage_error const& e) {
		TEST_CHECK(!e);
		++done;
	}, lt::disk_interface::flush_piece);
	disk->async_release_files(storage, [&] { ++done; });
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return done == 3; }));
	auto const before = disk->get_disk_io_stats();
	TEST_EQUAL(before.devices.size(), 1u);
	if (before.devices.empty()) return;
	TEST_EQUAL(before.devices.front().bytes_written, size);
	TEST_CHECK(!std::ifstream(target));

	priorities[lt::file_index_t{1}] = lt::default_priority;
	disk->async_set_file_priority(storage, priorities, [&](lt::storage_error const& e, auto) {
		TEST_CHECK(!e);
		++done;
	});
	disk->async_stop_torrent(storage, [&] { ++done; });
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return done == 5; }));
	std::vector<char> restored(size / 2);
	std::ifstream file(target, std::ios::binary);
	file.read(restored.data(), size / 2);
	TEST_EQUAL(file.gcount(), size / 2);
	TEST_CHECK(std::equal(restored.begin(), restored.end(), bytes.begin() + size / 2));
	auto const after = disk->get_disk_io_stats();
	TEST_EQUAL(after.devices.size(), 2u);
	for (auto const& d : after.devices)
	{
		bool const source = d.id == before.devices.front().id;
		TEST_EQUAL(d.bytes_read, source ? before.devices.front().bytes_read + size / 2 : 0);
		TEST_EQUAL(d.bytes_written, source ? size : size / 2);
	}
}

TORRENT_TEST_DISK_IO(disk_stats_inline_cross_disk)
{
	constexpr int size = lt::default_block_size;
	auto const root = lt::current_working_directory();
	auto const second = create_second_volume_path(root);
	if (second.empty()) return;
	auto const cleanup = lt::aux::scope_end([&] { lt::error_code ec; remove_all(second, ec); });
	auto const target = lt::combine_path(second, "data");
	lt::file_storage fs;
	fs.set_piece_length(size);
	fs.add_file("torrent/a", size);
	fs.add_file("torrent/b", size);
	fs.set_num_pieces(2);
	lt::renamed_files names;
	names.rename_file(fs, lt::file_index_t{1}, target);
	lt::aux::vector<lt::download_priority_t, lt::file_index_t> priorities;
	lt::storage_params params{fs, names, root, {}, lt::storage_mode_sparse, priorities, {}, true, false};
	params.has_initial_check = false;
	lt::piece_index_t const piece{1};
	auto const bytes = generate_piece(piece, size);
	std::ofstream(target, std::ios::binary).write(bytes.data(), size);
	bool done = false;
	lt::io_context ios;
	lt::counters cnt;
	auto sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 0);
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	auto disk = disk_io(ios, sett, cnt);
	auto storage = disk->new_torrent(params, {});
	auto const abort = lt::aux::scope_end([&] { disk->abort(true); });
	disk->async_read(storage, {piece, 0, size}, [&](lt::disk_buffer_holder b, lt::storage_error const& e) {
		TEST_CHECK(!e && b && std::memcmp(b.data(), bytes.data(), size) == 0);
		done = true;
	});
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return done; }));
	auto const layout = lt::aux::discover_disk_devices({fs, names}, root, root, [](auto) { return false; });
	auto const stats = disk->get_disk_io_stats();
	TEST_EQUAL(stats.devices.size(), 2u);
	for (auto const& d : stats.devices)
		TEST_EQUAL(d.bytes_read, d.id == layout.devices.back().identity ? size : 0);
}

TORRENT_TEST_DISK_IO(disk_io_cross_device)
{
	std::string const first = lt::current_working_directory();
	auto const path = create_second_volume_path(first);
	if (path.empty()) return;
	auto const cleanup = lt::aux::scope_end([&] {
		lt::error_code ec;
		remove_all(path, ec);
	});

	int const size = lt::default_block_size;
	lt::file_storage fs;
	fs.set_piece_length(size);
	fs.add_file("torrent/a", size + size / 2);
	fs.add_file("torrent/b", size + size / 2);
	fs.set_num_pieces(3);
	lt::renamed_files names;
	names.rename_file(fs, lt::file_index_t{1}, lt::combine_path(path, "b"));
	auto const layout = lt::aux::discover_disk_devices({fs, names}, first, first, [](auto) { return false; });
	if (layout.devices.size() == 1 && !std::getenv("LIBTORRENT_TEST_SECOND_VOLUME"))
	{
		std::printf("skipping cross-device disk I/O test: both paths use the same disk\n");
		return;
	}
	TEST_EQUAL(layout.devices.size(), 2u);

	lt::aux::vector<lt::download_priority_t, lt::file_index_t> const priorities;
	lt::storage_params const params{fs, names, first, {}, lt::storage_mode_t::storage_mode_sparse,
		priorities, {}, true, false};
	int written = 0;
	int read = 0;
	bool move_done = false;
	bool stopped = false;
	lt::piece_index_t const queued_piece{0};
	auto const queued_bytes = generate_piece(queued_piece, size);
	// Fill the first block before moving the file so sparse-copy support
	// doesn't change the number of bytes copied on different filesystems.
	lt::error_code ec;
	lt::create_directory("torrent", ec);
	TEST_CHECK(!ec);
	std::ofstream("torrent/a", std::ios::binary).write(queued_bytes.data(), size);

	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 1);
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	auto disk = disk_io(ios, sett, cnt);
	lt::storage_holder storage;
	auto const abort = lt::aux::scope_end([&] {
		disk->abort(true);
		ios.restart();
		ios.poll();
	});
	storage = disk->new_torrent(params, {});
	for (auto const piece : {lt::piece_index_t{1}, lt::piece_index_t{2}})
	{
		auto const bytes = generate_piece(piece, size);
		disk->async_write(storage, {piece, 0, size}, bytes.data(), {}, [&](lt::storage_error const& err) {
			TEST_CHECK(!err);
			++written;
		}, lt::disk_interface::flush_piece);
	}
	std::string const moved = lt::combine_path(path, "moved");
	disk->async_move_storage(storage, moved, lt::move_flags_t::always_replace_files,
		[&](lt::status_t, std::string const&, lt::storage_error const& err) {
			TEST_CHECK(!err);
			move_done = true;
		});
	disk->async_write(storage, {queued_piece, 0, size}, queued_bytes.data(), {}, [&](lt::storage_error const& err) {
		TEST_CHECK(!err);
		++written;
	}, lt::disk_interface::flush_piece);
	disk->submit_jobs();
	if (!wait_for_io(ios, [&] { return move_done && written == 3; }))
	{
		TEST_ERROR("moving the torrent timed out");
		return;
	}

	bool renamed = false;
	disk->async_rename_file(storage, lt::file_index_t{0}, lt::combine_path(first, "renamed-a"),
		[&](std::string const&, lt::file_index_t, lt::storage_error const& err) {
			TEST_CHECK(!err);
			renamed = true;
		});

	for (auto const piece : fs.piece_range())
	{
		disk->async_read(storage, {piece, 0, size}, [&, piece](lt::disk_buffer_holder buf, lt::storage_error const& err) {
			TEST_CHECK(!err);
			auto const bytes = generate_piece(piece, size);
			TEST_CHECK(buf && std::memcmp(buf.data(), bytes.data(), std::size_t(size)) == 0);
			++read;
		});
	}
	disk->async_stop_torrent(storage, [&] { stopped = true; });
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return renamed && stopped && read == 3; }));
	auto const stats = disk->get_disk_io_stats();
	TEST_EQUAL(stats.devices.size(), 2u);
	TEST_EQUAL(stats.pending_write_bytes, 0);
	TEST_EQUAL(stats.queued_jobs, 0);
	for (auto const& d : stats.devices)
	{
		TEST_CHECK(!d.id.empty() && !d.name.empty());
		// The 1.5-block file is copied out by the move and back by the
		// rename. Each disk also serves 1.5 blocks of ordinary reads.
		TEST_EQUAL(d.bytes_read, 3 * size);
		TEST_EQUAL(d.bytes_written, d.id == layout.devices.front().identity ? 2 * size : 4 * size);
	}

	renamed = false;
	disk->async_rename_file(storage, lt::file_index_t{0}, lt::combine_path(first, "same-volume"),
		[&](std::string const&, lt::file_index_t, lt::storage_error const& err) {
			TEST_CHECK(!err);
			renamed = true;
		});
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return renamed; }));

	// Updating the save path alone must also leave the counters unchanged.
	move_done = false;
	disk->async_move_storage(storage, first, lt::move_flags_t::reset_save_path_unchecked,
		[&](lt::status_t, std::string const&, lt::storage_error const& err) {
			TEST_CHECK(!err);
			move_done = true;
		});
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return move_done; }));
	auto const after = disk->get_disk_io_stats();
	TEST_EQUAL(after.devices.size(), stats.devices.size());
	if (after.devices.size() != stats.devices.size()) return;
	for (std::size_t i = 0; i < after.devices.size(); ++i)
	{
		TEST_EQUAL(after.devices[i].id, stats.devices[i].id);
		TEST_EQUAL(after.devices[i].bytes_read, stats.devices[i].bytes_read);
		TEST_EQUAL(after.devices[i].bytes_written, stats.devices[i].bytes_written);
	}
}

#if defined TORRENT_LINUX && defined F_SETLEASE
TORRENT_TEST(pread_fenced_partial_read_stats)
{
	constexpr int block = lt::default_block_size;
	auto const root = lt::current_working_directory();
	auto const second = create_second_volume_path(root);
	if (second.empty()) return;
	auto const cleanup = lt::aux::scope_end([&] { lt::error_code ec; remove_all(second, ec); });
	lt::file_storage fs;
	fs.set_piece_length(2 * block);
	fs.add_file("torrent/a", block);
	fs.add_file("torrent/b", block);
	fs.add_file("torrent/gate", block);
	fs.set_num_pieces(2);
	lt::renamed_files names;
	names.rename_file(fs, lt::file_index_t{1}, lt::combine_path(second, "b"));
	lt::aux::vector<lt::download_priority_t, lt::file_index_t> priorities;
	lt::storage_params params{fs, names, root, {}, lt::storage_mode_sparse, priorities, {}, true, false};
	lt::piece_index_t const piece{0};
	auto const data = generate_piece(piece, 2 * block);
	lt::error_code ec;
	lt::create_directory("torrent", ec);
	TEST_CHECK(!ec);
	std::ofstream("torrent/a", std::ios::binary).write(data.data(), block);
	std::ofstream("torrent/gate", std::ios::binary).write(data.data(), block);
	lt::aux::file_descriptor const first = ::open("torrent/a", O_RDWR | O_CLOEXEC);
	lt::aux::file_descriptor const gate = ::open("torrent/gate", O_RDWR | O_CLOEXEC);
	TEST_CHECK(first.fd() >= 0 && gate.fd() >= 0);
	if (first.fd() < 0 || gate.fd() < 0) return;
	auto const previous = std::signal(SIGIO, SIG_IGN);
	TEST_CHECK(previous != SIG_ERR);
	if (previous == SIG_ERR) return;
	auto const restore = lt::aux::scope_end([&] { std::signal(SIGIO, previous); });
	if (::fcntl(first.fd(), F_SETLEASE, F_WRLCK) < 0 || ::fcntl(gate.fd(), F_SETLEASE, F_WRLCK) < 0)
	{
		std::printf("skipping partial read stats test: file leases unavailable\n");
		return;
	}

	lt::io_context ios;
	lt::counters cnt;
	auto sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 1);
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	sett.set_int(lt::settings_pack::max_queued_disk_bytes, 64 * block);
	auto disk = lt::pread_disk_io_constructor(ios, sett, cnt);
	int done = 0;
	auto storage = disk->new_torrent(params, {});
	auto const abort = lt::aux::scope_end([&] {
		::fcntl(first.fd(), F_SETLEASE, F_UNLCK);
		::fcntl(gate.fd(), F_SETLEASE, F_UNLCK);
		disk->abort(true);
		ios.restart();
		ios.poll();
	});
	// Keep the fence up until the write and both reads are queued.
	disk->async_read(storage, {lt::piece_index_t{1}, 0, block}, [](lt::disk_buffer_holder b, lt::storage_error const& e) {
		TEST_CHECK(b && !e);
	});
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] {
		auto const s = disk->get_disk_io_stats();
		return std::any_of(s.devices.begin(), s.devices.end(), [](auto const& d) { return d.running.reads == 1; });
	}));
	disk->async_release_files(storage, [] {});
	disk->async_write(storage, {piece, block, block}, data.data() + block, {}, [&](lt::storage_error const& e) {
		TEST_CHECK(!e);
		++done;
	});
	for (int const offset : {0, block / 2})
	{
		disk->async_read(storage, {piece, offset, block}, [&, offset](lt::disk_buffer_holder b, lt::storage_error const& e) {
			TEST_CHECK(!e && b && std::memcmp(b.data(), data.data() + offset, block) == 0);
			++done;
		});
	}
	std::this_thread::sleep_for(10ms);
	TEST_EQUAL(::fcntl(gate.fd(), F_SETLEASE, F_UNLCK), 0);
	disk->submit_jobs();
	// The second read now needs only half a block on the first disk. The
	// cached disk must lose its queue entry before the first read finishes.
	TEST_CHECK(wait_for_io(ios, [&] {
		auto const s = disk->get_disk_io_stats();
		return s.io_busy == 1 && s.queued_jobs == 1;
	}));
	auto const waiting = disk->get_disk_io_stats();
	TEST_EQUAL(waiting.devices.size(), 2u);
	TEST_EQUAL(waiting.pending_write_bytes, block);
	for (auto const& d : waiting.devices)
	{
		bool const cached = d.pending_write_bytes != 0;
		TEST_EQUAL(d.queued.reads, cached ? 0 : 1);
		TEST_CHECK(cached ? d.oldest_queued_us == -1 : d.oldest_queued_us >= 9000);
	}
	TEST_EQUAL(::fcntl(first.fd(), F_SETLEASE, F_UNLCK), 0);
	TEST_CHECK(wait_for_io(ios, [&] { return done >= 2; }));
	disk->async_stop_torrent(storage, [&] { ++done; });
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return done == 4; }));
	for (auto const& d : disk->get_disk_io_stats().devices)
	{
		TEST_EQUAL(d.queued.reads, 0);
		TEST_EQUAL(d.bytes_read, d.bytes_written ? 0 : 2 * block + block / 2);
	}
}

enum class blocked_op { read, write, hash };

static void test_blocked_device(lt::disk_io_constructor_type const& disk_io, blocked_op const op)
{
	bool const write = op == blocked_op::write;
	bool const hash = op == blocked_op::hash;
	std::string const first = lt::current_working_directory();
	auto const other = create_second_volume_path(first);
	if (other.empty()) return;
	auto const cleanup = lt::aux::scope_end([&] {
		lt::error_code ec;
		remove_all(other, ec);
	});

	int const size = lt::default_block_size;
	lt::file_storage fs;
	fs.set_piece_length(size);
	fs.add_file("torrent/blocked", size);
	fs.add_file("torrent/file", size * 2);
	fs.set_num_pieces(3);
	lt::renamed_files names;
	names.rename_file(fs, lt::file_index_t{1}, lt::combine_path(other, "file"));
	auto const layout = lt::aux::discover_disk_devices({fs, names}, first, first, [](auto) { return false; });
	if (layout.devices.size() == 1 && !std::getenv("LIBTORRENT_TEST_SECOND_VOLUME"))
	{
		std::printf("skipping cross-device disk I/O test: both paths use the same disk\n");
		return;
	}
	TEST_EQUAL(layout.devices.size(), 2u);

	lt::file_storage seed_files;
	seed_files.set_piece_length(size);
	seed_files.add_file("file", size * 2);
	seed_files.set_num_pieces(2);

	lt::piece_index_t const slow_piece{0};
	lt::piece_index_t const fast_piece{1};
	auto const slow_bytes = generate_piece(slow_piece, size);
	auto const fast_bytes = generate_piece(fast_piece, size);
	lt::error_code ec;
	lt::create_directory("torrent", ec);
	TEST_CHECK(!ec);
	{
		std::ofstream slow_file("torrent/blocked", std::ios::binary);
		slow_file.write(slow_bytes.data(), size);
		std::ofstream fast_file(lt::combine_path(other, "file"), std::ios::binary);
		fast_file.write(fast_bytes.data(), size);
		TEST_CHECK(slow_file.good() && fast_file.good());
	}

	// A write lease blocks another thread's open() on this file. Release it
	// before joining the workers, including when a test times out.
	lt::aux::file_descriptor const lease = ::open("torrent/blocked", O_RDWR | O_CLOEXEC);
	TEST_CHECK(lease.fd() >= 0);
	if (lease.fd() < 0) return;
	auto const previous_signal = std::signal(SIGIO, SIG_IGN);
	if (previous_signal == SIG_ERR)
	{
		TEST_ERROR("could not ignore the lease-break signal");
		return;
	}
	auto const restore_signal = lt::aux::scope_end([&] { std::signal(SIGIO, previous_signal); });
	if (::fcntl(lease.fd(), F_SETLEASE, F_WRLCK) == -1)
	{
		// Some Linux filesystems (for example NFS) do not implement leases.
		std::printf("skipping blocking I/O test: the filesystem does not allow a write lease\n");
		return;
	}

	bool slow_completed = false;
	bool fast_read = false;
	bool fast_write = false;
	bool seed_read = false;
	bool stopped = false;
	bool canceled = false;
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 1);
	sett.set_int(lt::settings_pack::hashing_threads, hash ? 1 : 0);
	sett.set_int(lt::settings_pack::max_queued_disk_bytes, write ? size : 2 * size);
	auto disk = disk_io(ios, sett, cnt);
	lt::aux::vector<lt::download_priority_t, lt::file_index_t> const priorities;
	lt::storage_params const params{fs, names, first, {}, lt::storage_mode_t::storage_mode_sparse,
		priorities, {}, true, false};
	lt::storage_holder storage, seed;
	auto const abort = lt::aux::scope_end([&] {
		::fcntl(lease.fd(), F_SETLEASE, F_UNLCK);
		disk->abort(true);
		ios.restart();
		ios.poll();
	});
	storage = disk->new_torrent(params, {});
	seed = add_test_torrent(*disk, seed_files, other.c_str(), true, false);

	if (write)
	{
		disk->async_write(storage, {slow_piece, 0, size}, slow_bytes.data(), {}, [&](lt::storage_error const& err) {
			TEST_CHECK(!err);
			slow_completed = true;
		}, lt::disk_interface::flush_piece);
	}
	else if (hash)
	{
		disk->async_hash(storage, slow_piece, {}, lt::disk_interface::v1_hash,
			[&](lt::piece_index_t, lt::sha1_hash const& result, lt::storage_error const& err) {
				TEST_CHECK(!err);
				TEST_CHECK(result == lt::hasher(slow_bytes.data(), size).final());
				slow_completed = true;
			});
	}
	else
	{
		disk->async_read(storage, {slow_piece, 0, size}, [&](lt::disk_buffer_holder buf, lt::storage_error const& err) {
			TEST_CHECK(!err);
			TEST_CHECK(buf && std::memcmp(buf.data(), slow_bytes.data(), std::size_t(size)) == 0);
			slow_completed = true;
		});
	}
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return cnt[lt::counters::num_running_disk_jobs] > 0; }));

	disk->async_read(storage, {fast_piece, 0, size}, [&](lt::disk_buffer_holder buf, lt::storage_error const& err) {
		TEST_CHECK(!err);
		TEST_CHECK(buf && std::memcmp(buf.data(), fast_bytes.data(), std::size_t(size)) == 0);
		fast_read = true;
	});
	disk->async_write(storage, {lt::piece_index_t{2}, 0, size}, fast_bytes.data(), {}, [&](lt::storage_error const& err) {
		TEST_CHECK(!err);
		fast_write = true;
	}, lt::disk_interface::flush_piece);
	disk->async_read(seed, {lt::piece_index_t{0}, 0, size}, [&](lt::disk_buffer_holder buf, lt::storage_error const& err) {
		TEST_CHECK(!err);
		TEST_CHECK(buf && std::memcmp(buf.data(), fast_bytes.data(), std::size_t(size)) == 0);
		seed_read = true;
	});
	disk->submit_jobs();
	TEST_CHECK(wait_for_io(ios, [&] { return fast_read && fast_write && seed_read; }));
	TEST_CHECK(!slow_completed);

	bool const dedicated = hash && disk->get_disk_io_stats().backend != "POSIX";
	if (dedicated)
	{
		// Stop cancels volatile reads still waiting behind the busy hash worker.
		disk->async_hash(storage, fast_piece, {}, lt::disk_interface::v1_hash | lt::disk_interface::volatile_read,
			[&](lt::piece_index_t, lt::sha1_hash const&, lt::storage_error const& e) {
				TEST_CHECK(e.ec == boost::asio::error::operation_aborted);
				canceled = true;
			});
		TEST_EQUAL(disk->get_disk_io_stats().queued_jobs, 1);
	}
	disk->async_stop_torrent(storage, [&] { stopped = true; });
	disk->submit_jobs();
	auto const blocked = disk->get_disk_io_stats();
	TEST_EQUAL(blocked.io_busy, dedicated ? 0 : 1);
	TEST_EQUAL(blocked.hash_busy, dedicated ? 1 : 0);
	TEST_EQUAL(blocked.queued_jobs, 1);
	TEST_EQUAL(blocked.pending_write_bytes, write ? size : 0);
	TEST_EQUAL(blocked.write_limited, write);
	TEST_EQUAL(blocked.devices.size(), 2u);
	std::this_thread::sleep_for(10ms);
	auto const later = disk->get_disk_io_stats();
	TEST_EQUAL(later.total_queue_time_us, blocked.total_queue_time_us);
	TEST_EQUAL(later.total_jobs_started, blocked.total_jobs_started);
	for (std::size_t i = 0; i < blocked.devices.size(); ++i)
	{
		auto const& d = blocked.devices[i];
		TEST_EQUAL(d.queued.other, 1);
		TEST_CHECK(d.oldest_queued_us >= 0);
		TEST_CHECK(later.devices[i].oldest_queued_us > d.oldest_queued_us);
		if (d.id != layout.devices.front().identity) continue;
		TEST_EQUAL(d.running.reads, !write && !hash ? 1 : 0);
		TEST_EQUAL(d.running.hashes, hash ? 1 : 0);
		TEST_EQUAL(d.running.writes, write ? 1 : 0);
		TEST_EQUAL(d.write_limited, write);
		TEST_EQUAL(d.oldest_running_kind, hash ? "hash" : !write ? "read"
			: blocked.backend == "Pread/pwrite" ? "flush" : "write");
		TEST_CHECK(d.oldest_running_us >= 0);
		TEST_CHECK(later.devices[i].oldest_running_us > d.oldest_running_us);
	}
	TEST_EQUAL(::fcntl(lease.fd(), F_SETLEASE, F_UNLCK), 0);
	TEST_CHECK(wait_for_io(ios, [&] {
		auto const s = disk->get_disk_io_stats();
		return stopped && slow_completed && (!dedicated || canceled) && s.io_busy == 0 && s.hash_busy == 0;
	}));
	auto const released = disk->get_disk_io_stats();
	TEST_EQUAL(released.pending_write_bytes, 0);
	TEST_EQUAL(released.queued_jobs, 0);
	TEST_CHECK(!released.write_limited);
	TEST_CHECK(released.total_queue_time_us >= blocked.total_queue_time_us + 9000);
	for (auto const& d : released.devices)
	{
		TEST_EQUAL(d.oldest_queued_us, -1);
		TEST_EQUAL(d.oldest_running_us, -1);
		TEST_CHECK(d.oldest_running_kind.empty());
	}
}

TORRENT_TEST_DISK_IO(blocked_device_read) { test_blocked_device(disk_io, blocked_op::read); }
TORRENT_TEST_DISK_IO(blocked_device_write) { test_blocked_device(disk_io, blocked_op::write); }
TORRENT_TEST_DISK_IO(blocked_device_hash) { test_blocked_device(disk_io, blocked_op::hash); }
#endif

#if TORRENT_HAVE_MMAP || TORRENT_HAVE_MAP_VIEW_OF_FILE
// the default cutoff leaves every file in test_disk_io unmapped, so run the
// suite again with every file memory mapped.
TORRENT_TEST(test_disk_io_mmap_cutoff)
{
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::mmap_file_size_cutoff, 0);
	disk_io_test_suite(lt::mmap_disk_io_constructor, 3, false, false, sett);
}
#endif

// same as test_pread_disk_io, but raises a fence (a no-op async_clear_piece)
// before each piece's writes, so the writes and the hash are queued behind the
// fence. This exercises that a piece's hash still reflects every write posted
// before it once the fence is lowered.
TORRENT_TEST_DISK_IO(test_pread_disk_io_fence) { disk_io_test_suite(disk_io, 3, true); }

TORRENT_TEST_DISK_IO(test_disk_io_hash2_before_flush) { hash2_before_flush_suite(disk_io); }

TORRENT_TEST_DISK_IO(test_disk_io_read_pad_space)
{
	for (int const disk_threads : {0, 1})
		read_pad_space_impl(disk_io, disk_threads);
}

// a flush pass completes the writes of each piece it flushes, not only the
// ones of the whole pass when it ends. Each write takes 100 ms under
// simulate-slow=write, so the pieces written after the first one complete at
// least 100 ms apart
TORRENT_TEST(pread_disk_io_flush_completes_each_piece)
{
#ifdef TORRENT_SIMULATE_SLOW_WRITE
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 1);
	std::unique_ptr<lt::disk_interface> disk_thread = lt::pread_disk_io_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = lt::default_block_size;
	int const num_pieces = 5;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-torrent/file", piece_size * num_pieces, {});
	fs.set_num_pieces(num_pieces);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "test_flush_completes_each_piece", true, false);
	auto const stop_guard =
		lt::aux::scope_end([&] { stop_test_torrent(*disk_thread, ios, storage); });

	// generated up front, so that the other pieces are cached while the first
	// one is written, and a single pass writes them one after the other
	std::vector<std::vector<char>> buffers;
	for (lt::piece_index_t const p : fs.piece_range())
		buffers.push_back(generate_piece(p, piece_size));

	std::vector<std::chrono::steady_clock::time_point> completed(
		static_cast<std::size_t>(num_pieces));
	int num_completed = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		auto const i = static_cast<std::size_t>(static_cast<int>(p));
		disk_thread->async_write(
			storage,
			lt::peer_request{p, 0, piece_size},
			buffers[i].data(),
			{},
			[&, i](lt::storage_error const& ec) {
				TEST_CHECK(!ec);
				completed[i] = std::chrono::steady_clock::now();
				++num_completed;
			},
			lt::disk_interface::flush_piece);
	}
	disk_thread->submit_jobs();

	auto const start_time = lt::aux::time_now();
	while (num_completed < num_pieces)
	{
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > lt::seconds(10))
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_EQUAL(num_completed, num_pieces);

	auto const first = *std::min_element(completed.begin() + 1, completed.end());
	auto const last = *std::max_element(completed.begin() + 1, completed.end());
	TEST_CHECK(last - first >= std::chrono::milliseconds(200));
#endif
}

// with no disk threads, a flush pass runs on the thread that started it, and
// completing jobs from inside it runs the jobs a fence releases, which can
// start a nested pass. So the completions of a pass are delivered when it ends.
// The hash job is not submitted until the writes are posted, so the fence
// behind it stays up, the writes queue behind the fence, and one pass finds all
// of them ready
TORRENT_TEST(pread_disk_io_flush_no_disk_threads)
{
#ifdef TORRENT_SIMULATE_SLOW_WRITE
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 0);
	sett.set_int(lt::settings_pack::hashing_threads, 1);
	std::unique_ptr<lt::disk_interface> disk_thread = lt::pread_disk_io_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = lt::default_block_size;
	int const num_pieces = 11;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-torrent/file", piece_size * num_pieces, {});
	fs.set_num_pieces(num_pieces);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "test_flush_no_disk_threads", true, false);
	auto const stop_guard =
		lt::aux::scope_end([&] { stop_test_torrent(*disk_thread, ios, storage); });

	std::vector<std::vector<char>> buffers;
	for (lt::piece_index_t const p : fs.piece_range())
		buffers.push_back(generate_piece(p, piece_size));

	int fence_jobs_done = 0;
	disk_thread->async_hash(storage,
		lt::piece_index_t{0},
		{},
		lt::disk_interface::v1_hash,
		[&](lt::piece_index_t, lt::sha1_hash const&, lt::storage_error const&) {
			++fence_jobs_done;
		});
	disk_thread->async_clear_piece(
		storage, lt::piece_index_t{0}, [&](lt::piece_index_t) { ++fence_jobs_done; });

	int num_completed = 0;
	std::int64_t written_at_first_completion = -1;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		if (p == lt::piece_index_t{0})
			continue;
		auto const i = static_cast<std::size_t>(static_cast<int>(p));
		disk_thread->async_write(
			storage,
			lt::peer_request{p, 0, piece_size},
			buffers[i].data(),
			{},
			[&](lt::storage_error const& ec) {
				TEST_CHECK(!ec);
				if (num_completed++ == 0)
					written_at_first_completion = cnt[lt::counters::num_blocks_written];
			},
			lt::disk_interface::flush_piece);
	}
	disk_thread->submit_jobs();

	auto const start_time = lt::aux::time_now();
	while (num_completed < num_pieces - 1 || fence_jobs_done < 2)
	{
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > lt::seconds(20))
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_EQUAL(num_completed, num_pieces - 1);
	TEST_EQUAL(written_at_first_completion, num_pieces - 1);
#endif
}

// pread_disk_io only: prepare_read()'s partial_read path and the fence/write-back
// cache forward-progress the partial_fence case exercises are specific to that
// backend.
TORRENT_TEST(disk_io_unaligned_read_cache_miss_pread)
{
	unaligned_cross_block_read_impl(lt::pread_disk_io_constructor, 0x8000, read_case::cache_miss);
}

TORRENT_TEST(disk_io_unaligned_read_cache_hit_pread)
{
	unaligned_cross_block_read_impl(lt::pread_disk_io_constructor, 0x8000, read_case::cache_hit);
}

TORRENT_TEST(disk_io_partial_read_pread)
{
	unaligned_cross_block_read_impl(lt::pread_disk_io_constructor, 0x8000, read_case::partial);
}

TORRENT_TEST(disk_io_partial_read_fence_pread)
{
	unaligned_cross_block_read_impl(
		lt::pread_disk_io_constructor, 0x8000, read_case::partial_fence);
}

// flushing a piece with missing blocks counts only the blocks that were written
TORRENT_TEST_DISK_IO(test_disk_io_num_blocks_written)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = 4 * lt::default_block_size;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-torrent/file", piece_size * 2, {});
	fs.set_num_pieces(2);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "test_torrent_store_blocks_written", true, false);

	std::vector<char> const buffer = generate_piece(lt::piece_index_t{0}, piece_size);
	int writes_done = 0;
	// blocks 0 and 2 of a four-block piece
	for (int const block : {0, 2})
	{
		lt::peer_request req;
		req.piece = lt::piece_index_t{0};
		req.start = block * lt::default_block_size;
		req.length = lt::default_block_size;
		disk_thread->async_write(
			storage, req, buffer.data() + req.start, {}, [&](lt::storage_error const& ec) {
				TEST_CHECK(!ec);
				++writes_done;
			});
	}
	// release_files is a fence, the writes are flushed before it runs
	bool released = false;
	disk_thread->async_release_files(storage, [&] { released = true; });
	disk_thread->submit_jobs();

	auto const start_time = lt::aux::time_now();
	while (!released || writes_done < 2)
	{
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > lt::seconds(10))
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_EQUAL(writes_done, 2);
	TEST_EQUAL(cnt[lt::counters::num_blocks_written], 2);
}

// like test_pread_disk_io_fence, but raises a SECOND, stacked fence in the
// middle of each piece (after its first block), leaving a partial piece queued
// between two fences. Exercises forward progress when a stacked fence is
// re-raised over the writes reposted by the fence ahead of it.
TORRENT_TEST_DISK_IO(test_pread_disk_io_stacked_fence)
{
	disk_io_test_suite(disk_io, 3, false, true);
}

// A storage fence owns writes until it lowers, so they have not reached the
// disk cache when async_write() returns. They still own receive buffers and
// must count towards max_queued_disk_bytes just like cached writes do.
namespace {
#ifdef TORRENT_SIMULATE_SLOW_WRITE
void fenced_writes_apply_back_pressure(bool const abort_while_fenced)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::aio_threads, 1);
	sett.set_int(lt::settings_pack::hashing_threads, 0);
	sett.set_int(lt::settings_pack::max_queued_disk_bytes, 2 * lt::default_block_size);
	auto disk_thread = lt::pread_disk_io_constructor(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	lt::file_storage fs;
	fs.set_piece_length(lt::default_block_size);
	fs.add_file("fenced_back_pressure/file", 3 * lt::default_block_size, {});
	fs.set_num_pieces(3);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "fenced_back_pressure_store", true, false);

	int clears_done = 0;
	int writes_done = 0;
	auto observer = std::make_shared<counting_disk_observer>();
	std::vector<char> const buffer(std::size_t(lt::default_block_size), 'x');
	auto const on_write = [&](lt::storage_error const& e) {
		if (abort_while_fenced && e.ec)
			TEST_EQUAL(e.ec, lt::error_code(boost::asio::error::operation_aborted));
		else
			TEST_CHECK(!e.ec);
		++writes_done;
	};

	// Occupy the only disk thread in a slow write. This keeps the clear-piece
	// fence queued while the second write is synchronously parked behind it.
	bool const first = disk_thread->async_write(storage,
		lt::peer_request{0_piece, 0, lt::default_block_size},
		buffer.data(),
		observer,
		on_write,
		lt::disk_interface::flush_piece);
	TEST_EQUAL(first, false);
	disk_thread->submit_jobs();

	auto const write_deadline = lt::aux::time_now() + 10s;
	while (cnt[lt::counters::num_writing_threads] == 0 && lt::aux::time_now() < write_deadline)
		std::this_thread::sleep_for(1ms);
	TEST_CHECK(cnt[lt::counters::num_writing_threads] > 0);

	disk_thread->async_clear_piece(
		storage, 2_piece, [&clears_done](lt::piece_index_t) { ++clears_done; });
	bool const second = disk_thread->async_write(storage,
		lt::peer_request{1_piece, 0, lt::default_block_size},
		buffer.data(),
		observer,
		on_write,
		lt::disk_interface::flush_piece);

	TEST_EQUAL(second, true);
	TEST_EQUAL(observer->calls, 0);
	TEST_CHECK(cnt[lt::counters::blocked_disk_jobs] > 0);

	// A peer can disappear while its write is parked. Back-pressure must not
	// retain the observer or try to invoke it after destruction.
	auto expired_observer = std::make_shared<counting_disk_observer>();
	std::weak_ptr<lt::disk_observer> const weak_observer = expired_observer;
	TEST_CHECK(disk_thread->async_write(storage,
		lt::peer_request{2_piece, 0, lt::default_block_size},
		buffer.data(),
		expired_observer,
		on_write,
		lt::disk_interface::flush_piece));
	expired_observer.reset();
	TEST_CHECK(weak_observer.expired());

	disk_thread->submit_jobs();
	if (abort_while_fenced)
		disk_thread->abort(true);
	auto const deadline = lt::aux::time_now() + 20s;
	while ((clears_done != 1 || writes_done != 3 || observer->calls != 1)
		&& lt::aux::time_now() < deadline)
		ios.run_for(5ms);

	TEST_EQUAL(clears_done, 1);
	TEST_EQUAL(writes_done, 3);
	TEST_EQUAL(observer->calls, 1);
}
#endif // TORRENT_SIMULATE_SLOW_WRITE
}

TORRENT_TEST(pread_fenced_writes_apply_back_pressure)
{
#ifdef TORRENT_SIMULATE_SLOW_WRITE
	fenced_writes_apply_back_pressure(false);
	fenced_writes_apply_back_pressure(true);
#endif
}

// with disable_hash_checks a hash job must still flush and evict the piece,
// and the data must land on disk, without any hash being computed
static void test_skip_hash(lt::disk_io_constructor_type disk_io, bool const v1, bool const v2)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 1);
	sett.set_int(lt::settings_pack::aio_threads, 1);
	sett.set_bool(lt::settings_pack::disable_hash_checks, true);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = 4 * lt::default_block_size;
	int const num_pieces = 3;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-torrent/file", piece_size * num_pieces, {});
	fs.set_num_pieces(num_pieces);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "test_torrent_skip_hash", v1, v2);

	// the setting is latched when the torrent is added, flipping it
	// afterwards must not re-enable hashing
	sett.set_bool(lt::settings_pack::disable_hash_checks, false);
	disk_thread->settings_updated();

	std::vector<std::vector<char>> buffers;
	for (lt::piece_index_t const p : fs.piece_range())
		buffers.push_back(generate_piece(p, piece_size));

	// request hashes the way the engine does, the backend is expected to
	// skip the work
	lt::disk_job_flags_t const hash_flags = lt::disk_interface::flush_piece
		| (v1 ? lt::disk_interface::v1_hash : lt::disk_job_flags_t{});
	lt::aux::vector<lt::sha256_hash> v2_hashes(v2 ? piece_size / lt::default_block_size : 0);

	int writes_done = 0;
	int hashes_done = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		auto const& buf = buffers[std::size_t(static_cast<int>(p))];
		// out of order, so nothing in the cache can rely on sequential arrival
		for (int b = piece_size / lt::default_block_size - 1; b >= 0; --b)
		{
			disk_thread->async_write(storage,
				lt::peer_request{p, b * lt::default_block_size, lt::default_block_size},
				buf.data() + b * lt::default_block_size,
				{},
				[&](lt::storage_error const& ec) {
					TEST_CHECK(!ec);
					++writes_done;
				});
		}
		disk_thread->async_hash(storage,
			p,
			v2_hashes,
			hash_flags,
			[&](lt::piece_index_t, lt::sha1_hash const& h, lt::storage_error const& ec) {
				TEST_CHECK(!ec);
				if (ec)
					std::cout << "hash error: " << ec.ec.message() << std::endl;
				TEST_CHECK(h.is_all_zeros());
				++hashes_done;
			});
	}
	disk_thread->submit_jobs();

	int const expect_writes = num_pieces * piece_size / lt::default_block_size;
	auto const start_time = lt::aux::time_now();
	// a backend without worker threads holds no work on ios, so run_for()
	// leaves it stopped once the handlers have run
	ios.restart();
	for (;;)
	{
		ios.run_for(5ms);
		disk_thread->update_stats_counters(cnt);
		if (hashes_done == num_pieces && writes_done == expect_writes
			&& cnt[lt::counters::cached_blocks] == 0 && cnt[lt::counters::num_unhashed] == 0)
			break;
		if (lt::aux::time_now() - start_time > 10s)
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_EQUAL(hashes_done, num_pieces);
	TEST_EQUAL(writes_done, expect_writes);
	TEST_EQUAL(cnt[lt::counters::cached_blocks], 0);
	TEST_EQUAL(cnt[lt::counters::num_unhashed], 0);
	TEST_EQUAL(cnt[lt::counters::num_read_back], 0);
	for (auto const& h : v2_hashes)
		TEST_CHECK(h.is_all_zeros());

	// read it all back, the cache is empty so this comes from disk
	int reads_done = 0;
	for (lt::piece_index_t const p : fs.piece_range())
	{
		auto const& buf = buffers[std::size_t(static_cast<int>(p))];
		for (int b = 0; b < piece_size / lt::default_block_size; ++b)
		{
			disk_thread->async_read(storage,
				lt::peer_request{p, b * lt::default_block_size, lt::default_block_size},
				[&,
					expected = lt::span<char const>(buf).subspan(
						b * lt::default_block_size, lt::default_block_size)](
					lt::disk_buffer_holder h, lt::storage_error const& ec) {
					TEST_CHECK(!ec);
					TEST_CHECK(
						std::memcmp(h.data(), expected.data(), std::size_t(expected.size())) == 0);
					++reads_done;
				});
		}
	}
	disk_thread->submit_jobs();
	ios.restart();
	while (reads_done < expect_writes)
	{
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > 20s)
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_EQUAL(reads_done, expect_writes);
}

TORRENT_TEST_DISK_IO(test_disk_io_skip_hash_hybrid) { test_skip_hash(disk_io, true, true); }
TORRENT_TEST_DISK_IO(test_disk_io_skip_hash_v2) { test_skip_hash(disk_io, false, true); }
TORRENT_TEST_DISK_IO(test_disk_io_skip_hash_v1) { test_skip_hash(disk_io, true, false); }

// the last block of this piece is all pad and is never written, so the piece
// is not complete in the cache and its hash reads the pad from disk. The
// block that was written must still be flushed once the piece is hashed,
// without a flush_piece flag and without other disk jobs to trigger a flush
TORRENT_TEST_DISK_IO(test_disk_io_flush_after_hash_with_pad)
{
	lt::io_context ios;
	lt::counters cnt;
	lt::settings_pack sett = lt::default_settings();
	sett.set_int(lt::settings_pack::hashing_threads, 1);
	sett.set_int(lt::settings_pack::aio_threads, 1);
	std::unique_ptr<lt::disk_interface> disk_thread = disk_io(ios, sett, cnt);
	// ~pread_disk_io asserts that abort() has been called
	auto const abort_guard = lt::aux::scope_end([&] { disk_thread->abort(true); });

	int const piece_size = 2 * lt::default_block_size;
	int const file_size = lt::default_block_size - 100;
	lt::file_storage fs;
	fs.set_piece_length(piece_size);
	fs.add_file("test-torrent/file-0", file_size, {});
	fs.add_file("test-torrent/.pad/16484", piece_size - file_size, lt::file_storage::flag_pad_file);
	fs.add_file("test-torrent/file-1", piece_size, {});
	fs.set_num_pieces(2);
	lt::storage_holder storage =
		add_test_torrent(*disk_thread, fs, "test_torrent_store_pad", true, false);

	lt::piece_index_t const piece{0};
	std::vector<char> buffer = generate_piece(piece, piece_size);
	std::fill(buffer.begin() + file_size, buffer.end(), char(0));

	int writes_done = 0;
	disk_thread->async_write(storage,
		lt::peer_request{piece, 0, lt::default_block_size},
		buffer.data(),
		{},
		[&](lt::storage_error const& ec) {
			TEST_CHECK(!ec);
			++writes_done;
		});

	bool hashed = false;
	disk_thread->async_hash(storage,
		piece,
		{},
		lt::disk_interface::v1_hash,
		[&](lt::piece_index_t, lt::sha1_hash const& h, lt::storage_error const& ec) {
			TEST_CHECK(!ec);
			TEST_CHECK(h == lt::hasher(buffer).final());
			hashed = true;
		});
	disk_thread->submit_jobs();

	auto const start_time = lt::aux::time_now();
	while (!hashed || writes_done < 1)
	{
		ios.run_for(5ms);
		if (lt::aux::time_now() - start_time > lt::seconds(10))
		{
			TEST_ERROR("timeout");
			break;
		}
	}
	TEST_CHECK(hashed);
	TEST_EQUAL(writes_done, 1);
}

namespace {

void set_read_job(lt::aux::pread_disk_job& j,
	std::shared_ptr<lt::aux::pread_storage> const& storage,
	lt::piece_index_t const piece,
	int const offset,
	int const size)
{
	j.flags = {};
	j.action = lt::aux::job::read{};
	j.storage = storage;
	auto& r = std::get<lt::aux::job::read>(j.action);
	r.piece = piece;
	r.offset = offset;
	r.buffer_size = std::uint16_t(size);
}

}

// Covers what collect_read_batch()'s predicate rejects, and that the expected
// end offset advances across merged jobs. Every other read test only ever
// queues a contiguous run of same-storage reads, so a predicate that stopped
// rejecting would go unnoticed there and hand peers the wrong bytes. The queue
// mechanics the predicate drives (stop at the first non-match, order, the
// match cap) are covered by test_fence.cpp's disk_io_thread_pool_extract_matching.
// collect_read_batch() only compares the storage pointer, piece and offset, so
// this runs against two storages instead of a disk_interface session, and
// nothing here touches the disk.
TORRENT_TEST(pread_disk_io_collect_read_batch)
{
	// m_files is held by reference, so fs has to outlive both storages
	lt::file_storage fs;
	fs.set_piece_length(lt::default_block_size);
	fs.add_file("test-torrent/file", lt::default_block_size, {});
	fs.set_num_pieces(1);

	lt::aux::vector<lt::download_priority_t, lt::file_index_t> priorities;
	lt::renamed_files rf;
	lt::storage_params const params{
		fs,
		rf,
		"test_collect_read_batch",
		{},
		lt::storage_mode_t::storage_mode_sparse,
		priorities,
		lt::sha1_hash{},
		true,
		false,
	};
	lt::aux::file_pool files;
	auto const storage_a = std::make_shared<lt::aux::pread_storage>(params, files);
	auto const storage_b = std::make_shared<lt::aux::pread_storage>(params, files);

	lt::io_context ios;
	lt::aux::disk_io_thread_pool pool(
		[](lt::aux::disk_io_thread_pool&, lt::executor_work_guard<lt::io_context::executor_type>) {
		},
		ios);

	// the expected end offset advances with each merged job, so a contiguous run
	// merges and the first non-contiguous job is rejected
	{
		lt::aux::pread_disk_job first;
		set_read_job(first, storage_a, lt::piece_index_t(0), 0, 16384);

		lt::aux::pread_disk_job test_job[3];
		set_read_job(test_job[0], storage_a, lt::piece_index_t(0), 16384, 16384);
		set_read_job(test_job[1], storage_a, lt::piece_index_t(0), 32768, 16384);
		set_read_job(test_job[2], storage_a, lt::piece_index_t(0), 65536, 16384); // gap

		for (auto& j : test_job)
			pool.push_back(&j);

		lt::jobqueue_t batch;
		lt::aux::collect_read_batch(&first, pool, batch);

		// ascending offsets, the order readv() fills the iovec in
		TEST_EQUAL(batch.size(), 2);
		TEST_CHECK(batch.first() == &test_job[0]);
		batch.pop_front();
		TEST_CHECK(batch.first() == &test_job[1]);
		batch.pop_front();

		TEST_CHECK(pool.pop_front() == &test_job[2]);
		TEST_CHECK(pool.empty());
	}

	// a job on a different storage never matches, even with a contiguous offset
	{
		lt::aux::pread_disk_job first;
		set_read_job(first, storage_a, lt::piece_index_t(0), 0, 16384);

		lt::aux::pread_disk_job other;
		set_read_job(other, storage_b, lt::piece_index_t(0), 16384, 16384);
		pool.push_back(&other);

		lt::jobqueue_t batch;
		lt::aux::collect_read_batch(&first, pool, batch);

		TEST_CHECK(batch.empty());
		TEST_CHECK(pool.pop_front() == &other);
		TEST_CHECK(pool.empty());
	}

	// a job for a different piece never matches
	{
		lt::aux::pread_disk_job first;
		set_read_job(first, storage_a, lt::piece_index_t(0), 0, 16384);

		lt::aux::pread_disk_job other;
		set_read_job(other, storage_a, lt::piece_index_t(1), 16384, 16384);
		pool.push_back(&other);

		lt::jobqueue_t batch;
		lt::aux::collect_read_batch(&first, pool, batch);

		TEST_CHECK(batch.empty());
		TEST_CHECK(pool.pop_front() == &other);
		TEST_CHECK(pool.empty());
	}

	// a non-read job never matches, even with a matching storage/piece/offset
	{
		lt::aux::pread_disk_job first;
		set_read_job(first, storage_a, lt::piece_index_t(0), 0, 16384);

		lt::aux::pread_disk_job other;
		other.flags = {};
		other.storage = storage_a;
		other.action = lt::aux::job::write{};
		auto& w = std::get<lt::aux::job::write>(other.action);
		w.piece = lt::piece_index_t(0);
		w.offset = 16384;
		w.buffer_size = 16384;
		pool.push_back(&other);

		lt::jobqueue_t batch;
		lt::aux::collect_read_batch(&first, pool, batch);

		TEST_CHECK(batch.empty());
		TEST_CHECK(pool.pop_front() == &other);
		TEST_CHECK(pool.empty());
	}

	// an aborted read job never matches, even with a matching storage/piece/offset
	{
		lt::aux::pread_disk_job first;
		set_read_job(first, storage_a, lt::piece_index_t(0), 0, 16384);

		lt::aux::pread_disk_job other;
		set_read_job(other, storage_a, lt::piece_index_t(0), 16384, 16384);
		other.flags |= lt::aux::disk_job::aborted;
		pool.push_back(&other);

		lt::jobqueue_t batch;
		lt::aux::collect_read_batch(&first, pool, batch);

		TEST_CHECK(batch.empty());
		TEST_CHECK(pool.pop_front() == &other);
		TEST_CHECK(pool.empty());
	}
}
