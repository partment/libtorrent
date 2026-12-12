/*

Copyright (c) 2016, 2019-2022, Arvid Norberg
Copyright (c) 2017-2018, Steven Siloti
Copyright (c) 2020, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"
#include "libtorrent/posix_disk_io.hpp"
#include "libtorrent/add_torrent_params.hpp"
#include "libtorrent/aux_/ceil_div.hpp"
#include "libtorrent/aux_/disk_buffer_pool.hpp"
#include "libtorrent/aux_/disk_completed_queue.hpp"
#include "libtorrent/aux_/disk_device_scheduler.hpp"
#include "libtorrent/aux_/disk_job.hpp"
#include "libtorrent/aux_/platform_util.hpp"
#include "libtorrent/aux_/posix_storage.hpp"
#include "libtorrent/aux_/scope_end.hpp"
#include "libtorrent/aux_/storage_array.hpp"
#include "libtorrent/aux_/storage_utils.hpp"
#include "libtorrent/aux_/throw.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/performance_counters.hpp"
#include "libtorrent/settings_pack.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace libtorrent {
namespace {

using aux::disk_job;
namespace job = aux::job;

struct posix_torrent
{
	posix_torrent(storage_params const& params, std::shared_ptr<void> owner_, bool const skip_hash_checks)
		: owner(std::move(owner_))
		, storage(params, skip_hash_checks)
	{}

	// The storage refers into the file_storage owned by the torrent.
	std::shared_ptr<void> const owner;
	aux::posix_storage storage;

	void set_storage_index(storage_index_t const index) { id = index; }

	storage_index_t id{0};
	aux::disk_device_scheduler::device_set running_devices;
	int running = 0;
	bool fence_running = false;
	bool removed = false;
};

struct posix_disk_job : disk_job
{
	std::shared_ptr<posix_torrent> storage;
	std::unique_ptr<aux::vector<std::string, file_index_t>> links;
	bool exclusive = false;
};


struct posix_disk_io final : disk_interface
{
	posix_disk_io(io_context& ios, settings_interface const& sett, counters& cnt)
		: m_settings(sett)
		, m_stats_counters(cnt)
		, m_ios(ios)
		, m_completed_jobs([](disk_job** jobs, int const count) {
			for (int i = 0; i < count; ++i) delete static_cast<posix_disk_job*>(jobs[i]);
		}, cnt)
		, m_threads([this](auto& pool, auto work) { thread_fun(pool, std::move(work)); }, ios)
	{
		settings_updated();
	}

	void settings_updated() override
	{
		std::lock_guard<std::mutex> l(m_job_mutex);
		m_devices.set_cache_blocks(m_settings.get_int(settings_pack::max_queued_disk_bytes) / default_block_size);
		refresh_disk_threads();
	}

	storage_holder new_torrent(storage_params const& params, std::shared_ptr<void> const& owner) override
	{
		auto st = std::make_shared<posix_torrent>(
			params, owner, m_settings.get_bool(settings_pack::disable_hash_checks));
		auto layout = !params.has_initial_check && m_threads.max_threads() == 0
			? st->storage.disk_devices() : aux::initial_disk_devices(std::string(params.path));
		std::unique_lock<std::mutex> l(m_job_mutex);
		storage_index_t const idx = m_torrents.add(st);
		auto rollback = aux::scope_end([&] {
			m_devices.remove_storage(idx);
			m_torrents.remove(idx);
		});
		st->storage.device_map = m_devices.set_storage(idx, params.files, std::move(layout));
		refresh_disk_threads();
		rollback.disarm();
		l.unlock();
		storage_holder holder{idx, *this};
		if (!params.has_initial_check && m_threads.max_threads() > 0)
			enqueue(make_job(idx, {}, job::check_fastresume{{}, nullptr, nullptr, false}));
		return holder;
	}

	void remove_torrent(storage_index_t const idx) override
	{
		std::shared_ptr<posix_torrent> st;
		{
			std::lock_guard<std::mutex> l(m_job_mutex);
			st = m_torrents[idx];
			st->removed = true;
			m_devices.remove_storage(idx);
			m_torrents.remove(idx);
			refresh_disk_threads();
			m_threads.notify_all();
		}
	}

	void abort(bool const wait) override
	{
		{
			std::lock_guard<std::mutex> l(m_job_mutex);
			if (m_abort) return;
			m_abort = true;
			m_threads.submit_jobs();
		}
		m_threads.abort(wait);
	}

	void async_read(storage_index_t const storage, peer_request const& r,
		std::function<void(disk_buffer_holder, storage_error const&)> handler, disk_job_flags_t const flags) override
	{
		enqueue(make_job(storage, flags, job::read{std::move(handler), {}, std::uint16_t(r.length), r.piece, r.start}));
	}

	bool async_write(storage_index_t const storage, peer_request const& r,
		char const* buf, std::shared_ptr<disk_observer> observer,
		std::function<void(storage_error const&)> handler, disk_job_flags_t const flags) override
	{
		disk_buffer_holder buffer(m_buffer_pool, m_buffer_pool.allocate_buffer("receive buffer"));
		if (!buffer) aux::throw_ex<std::bad_alloc>();
		std::memcpy(buffer.data(), buf, std::size_t(r.length));
		auto j = make_job(storage, flags,
			job::write{std::move(handler), std::move(buffer), r.piece, r.start, std::uint16_t(r.length)});
		bool back_pressure;
		{
			std::lock_guard<std::mutex> l(m_job_mutex);
			back_pressure = m_devices.account_write(storage, r, observer,
				std::get<job::write>(j->action).handler, false, true);
		}
		enqueue(std::move(j));
		return back_pressure;
	}

	void async_hash(storage_index_t const storage, piece_index_t const piece,
		span<sha256_hash> block_hashes, disk_job_flags_t const flags,
		std::function<void(piece_index_t, sha1_hash const&, storage_error const&)> handler) override
	{
		enqueue(make_job(storage, flags, job::hash{std::move(handler), piece, block_hashes, {}}));
	}

	void async_hash2(storage_index_t const storage, piece_index_t const piece, int const offset,
		disk_job_flags_t const flags, job::hash2::handler_t handler) override
	{
		enqueue(make_job(storage, flags, job::hash2{std::move(handler), piece, offset, {}}));
	}

	void async_move_storage(storage_index_t const storage, std::string path, move_flags_t const flags,
		std::function<void(status_t, std::string const&, storage_error const&)> handler) override
	{
		enqueue(make_job(storage, {}, job::move_storage{std::move(handler), std::move(path), flags}));
	}

	void async_release_files(storage_index_t const storage, std::function<void()> handler) override
	{
		enqueue(make_job(storage, {}, job::release_files{std::move(handler)}));
	}

	void async_delete_files(storage_index_t const storage, remove_flags_t const flags,
		std::function<void(storage_error const&)> handler) override
	{
		enqueue(make_job(storage, {}, job::delete_files{std::move(handler), flags}));
	}

	void async_check_files(storage_index_t const storage, add_torrent_params const* resume_data,
		aux::vector<std::string, file_index_t> links,
		std::function<void(status_t, storage_error const&)> handler) override
	{
		auto j = make_job(storage, {}, job::check_fastresume{std::move(handler), nullptr, resume_data});
		j->links = std::make_unique<aux::vector<std::string, file_index_t>>(std::move(links));
		enqueue(std::move(j));
	}

	void async_rename_file(storage_index_t const storage, file_index_t const idx, std::string name,
		std::function<void(std::string const&, file_index_t, storage_error const&)> handler) override
	{
		enqueue(make_job(storage, {}, job::rename_file{std::move(handler), idx, std::move(name)}));
	}

	void async_stop_torrent(storage_index_t const storage, std::function<void()> handler) override
	{
		enqueue(make_job(storage, {}, job::stop_torrent{std::move(handler)}));
	}

	void async_set_file_priority(storage_index_t const storage, aux::vector<download_priority_t, file_index_t> prio,
		std::function<void(storage_error const&, aux::vector<download_priority_t, file_index_t>)> handler) override
	{
		enqueue(make_job(storage, {}, job::file_priority{std::move(handler), std::move(prio)}));
	}

	void async_clear_piece(storage_index_t const storage, piece_index_t const piece,
		std::function<void(piece_index_t)> handler) override
	{
		enqueue(make_job(storage, {}, job::clear_piece{std::move(handler), piece}));
	}

	void submit_jobs() override
	{
		std::lock_guard<std::mutex> l(m_job_mutex);
		m_threads.submit_jobs();
	}

	disk_io_stats get_disk_io_stats() const override
	{
		std::lock_guard<std::mutex> l(m_job_mutex);
		return m_devices.snapshot("POSIX", m_settings.get_int(settings_pack::aio_threads),
			m_threads.max_threads(), 0, m_settings.get_int(settings_pack::max_queued_disk_bytes), {});
	}

	void update_stats_counters(counters& c) const override
	{
		std::lock_guard<std::mutex> l(m_job_mutex);
		c.set_value(counters::queued_disk_jobs, m_threads.queue_size());
		c.set_value(counters::disk_blocks_in_use, m_buffer_pool.in_use());
	}

	std::vector<open_file_state> get_status(storage_index_t) const override { return {}; }

private:
	void refresh_disk_threads()
	{
		m_threads.set_max_threads(m_devices.thread_limit(m_settings.get_int(settings_pack::aio_threads)));
	}

	void refresh_storage_devices(posix_torrent const& st,
		std::optional<file_index_t> const file = {})
	{
		auto layout = st.storage.disk_devices(file);
		std::lock_guard<std::mutex> l(m_job_mutex);
		if (st.removed) return;
		if (file) m_devices.set_file(st.id, *file, std::move(layout));
		else m_devices.set_storage(st.id, st.storage.files(), std::move(layout));
		refresh_disk_threads();
	}

	template <typename Action>
	std::unique_ptr<posix_disk_job> make_job(storage_index_t const index, disk_job_flags_t const flags, Action action)
	{
		auto j = std::make_unique<posix_disk_job>();
		j->storage = m_torrents[index];
		j->flags = flags;
		j->exclusive = !(std::is_same_v<Action, job::read> || std::is_same_v<Action, job::write>
			|| std::is_same_v<Action, job::hash> || std::is_same_v<Action, job::hash2>);
		j->action = std::move(action);
#if TORRENT_DISK_LATENCY_STATS
		j->start_time = aux::steady_clock::now();
#endif
		return j;
	}

	void enqueue(std::unique_ptr<posix_disk_job> j)
	{
		std::unique_lock<std::mutex> l(m_job_mutex);
		if (m_abort)
		{
			m_completed_jobs.abort_job(m_ios, j.release());
			return;
		}
		m_devices.enqueue(*j->storage->storage.device_map, *j);
		m_threads.push_back(j.release());
		if (m_threads.max_threads() > 0) return;

		// With zero disk threads, preserve synchronous file access. An active
		// thread from before a settings change can finish its storage's queue.
		aux::disk_device_scheduler::device_set drives;
		while (auto* const queued = next_job(drives)) run_job(queued, drives, l);
	}

	posix_disk_job* next_job(aux::disk_device_scheduler::device_set& drives)
	{
		struct blocked_jobs
		{
			aux::disk_device_scheduler::device_set devices;
			bool fence = false;
		};
		std::map<posix_torrent const*, blocked_jobs> skipped;
		aux::disk_device_scheduler::device_set skipped_devices;
		return static_cast<posix_disk_job*>(m_threads.pop_first([&](disk_job* const base) {
			auto const& j = *static_cast<posix_disk_job*>(base);
			auto const& st = *j.storage;
			if (st.fence_running) return false;
			auto const earlier = skipped.find(&st);
			if (earlier != skipped.end() && earlier->second.fence) return false;

			// Keep jobs on each disk in order. For a move or another exclusive
			// operation, wait for all earlier jobs and hold back all later ones.
			bool const exclusive = j.exclusive || st.removed;
			auto target = st.removed ? aux::disk_device_scheduler::device_set{} : m_devices.devices_for(st.id, j);
			bool const blocked = exclusive ? st.running != 0 || earlier != skipped.end()
				: aux::disk_device_scheduler::devices_overlap(st.running_devices, target)
					|| (earlier != skipped.end() && aux::disk_device_scheduler::devices_overlap(earlier->second.devices, target));
			if (blocked || !m_devices.can_dispatch(target, false, m_threads.max_threads(), skipped_devices))
			{
				auto& entry = skipped[&st];
				entry.fence = exclusive;
				aux::disk_device_scheduler::merge_devices(entry.devices, target);
				return false;
			}
			drives = std::move(target);
			return true;
		}));
	}

	void thread_fun(aux::disk_io_thread_pool& pool, executor_work_guard<io_context::executor_type> work)
	{
		TORRENT_UNUSED(work);
		aux::set_thread_name("libtorrent-disk-thread");
		std::unique_lock<std::mutex> l(m_job_mutex);
		m_stats_counters.inc_stats_counter(counters::num_running_threads);
		for (;;)
		{
			posix_disk_job* j = nullptr;
			aux::disk_device_scheduler::device_set drives;
			auto const result = pool.wait_for_job(l, [&] {
				j = next_job(drives);
				return j != nullptr;
			});
			if (result == aux::wait_result::exit_thread) break;
			if (result == aux::wait_result::new_job) run_job(j, drives, l);
		}
		m_stats_counters.inc_stats_counter(counters::num_running_threads, -1);
	}

	void run_job(posix_disk_job* const j, aux::disk_device_scheduler::device_set const& drives,
		std::unique_lock<std::mutex>& l)
	{
		auto const st = j->storage;
		++st->running;
		st->fence_running = j->exclusive || st->removed;
		aux::disk_device_scheduler::merge_devices(st->running_devices, drives);
		m_devices.start(drives, false);
		bool const cancel = m_abort && (std::holds_alternative<job::hash>(j->action)
			|| std::holds_alternative<job::hash2>(j->action));
		auto const active = m_devices.begin_job(*st->storage.device_map, *j, false, cancel);
		l.unlock();

		m_stats_counters.inc_stats_counter(counters::num_running_disk_jobs);
		try
		{
			if (!cancel) std::visit([&](auto& a) {
				if constexpr (!std::is_same_v<std::decay_t<decltype(a)>, job::partial_read>)
					do_job(a, *j);
			}, j->action);
		}
		catch (boost::system::system_error const& err)
		{
			j->error = storage_error(err.code(), operation_t::exception);
		}
		catch (std::bad_alloc const&)
		{
			j->error = storage_error(errors::no_memory, operation_t::exception);
		}
		catch (std::exception const&)
		{
			j->error = storage_error(boost::asio::error::fault, operation_t::exception);
		}
		if (j->error.operation == operation_t::exception) j->ret |= disk_status::fatal_disk_error;
		if (cancel)
		{
			j->error = storage_error(boost::asio::error::operation_aborted);
			j->ret = disk_status::fatal_disk_error;
			j->flags |= disk_job::aborted;
		}
		if (auto* const write = std::get_if<job::write>(&j->action)) write->buf.reset();
		m_stats_counters.inc_stats_counter(counters::num_running_disk_jobs, -1);

		jobqueue_t completed;
#if TORRENT_USE_ASSERTS
		j->job_posted = true;
#endif
		completed.push_back(j);
		m_completed_jobs.append(m_ios, std::move(completed));

		l.lock();
		m_devices.end_job(active);
		m_devices.finish(drives, false);
		--st->running;
		st->fence_running = false;
		for (auto* const drive : drives)
			st->running_devices.erase(std::find(st->running_devices.begin(), st->running_devices.end(), drive));
		m_threads.notify_one();
	}

	void do_job(job::read& a, posix_disk_job& j)
	{
		a.buf = disk_buffer_holder(m_buffer_pool, m_buffer_pool.allocate_buffer("send buffer"));
		if (!a.buf)
		{
			j.error = storage_error(errors::no_memory, operation_t::alloc_cache_piece);
			return;
		}
		auto const start = aux::steady_clock::now();
		j.storage->storage.read(m_settings, {a.buf.data(), a.buffer_size}, a.piece, a.offset, j.error);
		if (j.error) return;
		auto const time = total_microseconds(aux::steady_clock::now() - start);
		m_stats_counters.inc_stats_counter(counters::num_blocks_read);
		m_stats_counters.inc_stats_counter(counters::num_read_ops);
		m_stats_counters.inc_stats_counter(counters::disk_read_time, time);
		m_stats_counters.inc_stats_counter(counters::disk_job_time, time);
	}

	void do_job(job::write& a, posix_disk_job& j)
	{
		auto const start = aux::steady_clock::now();
		m_stats_counters.inc_stats_counter(counters::num_writing_threads);
		auto done = aux::scope_end([&] { m_stats_counters.inc_stats_counter(counters::num_writing_threads, -1); });
		j.storage->storage.write(m_settings, {a.buf.data(), a.buffer_size}, a.piece, a.offset, j.error);
		if (j.error) return;
		auto const time = total_microseconds(aux::steady_clock::now() - start);
		m_stats_counters.inc_stats_counter(counters::num_blocks_written);
		m_stats_counters.inc_stats_counter(counters::num_write_ops);
		m_stats_counters.inc_stats_counter(counters::disk_write_time, time);
		m_stats_counters.inc_stats_counter(counters::disk_job_time, time);
	}

	void do_job(job::hash& a, posix_disk_job& j)
	{
		auto& st = *j.storage;
		if (st.storage.disable_hash_checks()) return;

		auto const start = aux::steady_clock::now();
		disk_buffer_holder buffer(m_buffer_pool, m_buffer_pool.allocate_buffer("hash buffer"));
		if (!buffer)
		{
			j.error = storage_error(errors::no_memory, operation_t::alloc_cache_piece);
			return;
		}

		bool const v1 = bool(j.flags & disk_interface::v1_hash);
		bool const v2 = !a.block_hashes.empty();
		int const size = v1 ? st.storage.files().piece_size(a.piece) : 0;
		int const size2 = v2 ? st.storage.files().piece_size2(a.piece) : 0;
		int const blocks = aux::ceil_div(std::max(size, size2), default_block_size);
		TORRENT_ASSERT(!v2 || a.block_hashes.size() >= st.storage.files().blocks_in_piece2(a.piece));
		hasher ph;
		for (int i = 0; i < blocks; ++i)
		{
			int const offset = i * default_block_size;
			int const len1 = std::clamp(size - offset, 0, default_block_size);
			int const len2 = std::clamp(size2 - offset, 0, default_block_size);
			span<char> const buf{buffer.data(), std::max(len1, len2)};
			int const read = st.storage.read(m_settings, buf, a.piece, offset, j.error);
			if (read <= 0) break;
			if (len1 > 0) ph.update(buf.first(std::min(read, len1)));
			if (len2 > 0) a.block_hashes[i] = hasher256(buf.first(std::min(read, len2))).final();
		}
		if (v1) a.piece_hash = ph.final();
		if (!j.error) count_hash_read(start, blocks);
	}

	void do_job(job::hash2& a, posix_disk_job& j)
	{
		auto const start = aux::steady_clock::now();
		disk_buffer_holder buffer(m_buffer_pool, m_buffer_pool.allocate_buffer("hash buffer"));
		if (!buffer)
		{
			j.error = storage_error(errors::no_memory, operation_t::alloc_cache_piece);
			return;
		}
		int const size = std::min(default_block_size, j.storage->storage.files().piece_size2(a.piece) - a.offset);
		span<char> const buf{buffer.data(), size};
		int const read = j.storage->storage.read(m_settings, buf, a.piece, a.offset, j.error);
		hasher256 ph;
		if (read > 0) ph.update(buf.first(read));
		a.piece_hash2 = ph.final();
		if (!j.error) count_hash_read(start, 1);
	}

	void count_hash_read(aux::steady_clock::time_point const start, int const blocks)
	{
		auto const time = total_microseconds(aux::steady_clock::now() - start);
		m_stats_counters.inc_stats_counter(counters::num_read_back, blocks);
		m_stats_counters.inc_stats_counter(counters::num_blocks_read, blocks);
		m_stats_counters.inc_stats_counter(counters::num_read_ops, blocks);
		m_stats_counters.inc_stats_counter(counters::disk_hash_time, time);
		m_stats_counters.inc_stats_counter(counters::disk_job_time, time);
	}

	void do_job(job::move_storage& a, posix_disk_job& j)
	{
		std::tie(j.ret, a.path) = j.storage->storage.move_storage(a.path, a.move_flags, j.error);
		refresh_storage_devices(*j.storage);
	}

	void do_job(job::release_files&, posix_disk_job& j) { j.storage->storage.release_files(); }
	void do_job(job::stop_torrent&, posix_disk_job& j) { j.storage->storage.release_files(); }
	void do_job(job::clear_piece&, posix_disk_job&) {}

	void do_job(job::delete_files& a, posix_disk_job& j) { j.storage->storage.delete_files(a.flags, j.error); }

	void do_job(job::check_fastresume& a, posix_disk_job& j)
	{
		auto& st = *j.storage;
		if (!a.verify_files)
		{
			refresh_storage_devices(st);
			return;
		}
		j.ret = st.storage.initialize(m_settings, j.error);
		if (j.error)
		{
			j.ret |= disk_status::fatal_disk_error;
			return;
		}

		add_torrent_params const empty;
		auto const& resume = a.resume_data ? *a.resume_data : empty;
		bool const verified = st.storage.verify_resume_data(resume, *j.links, j.error);
		refresh_storage_devices(st);
		if (m_settings.get_bool(settings_pack::no_recheck_incomplete_resume)) return;
		storage_error ignored;
		if (aux::contains_resume_data(resume) ? !verified : st.storage.has_any_file(ignored))
			j.ret |= disk_status::need_full_check;
	}

	void do_job(job::rename_file& a, posix_disk_job& j)
	{
		j.storage->storage.rename_file(a.file_index, a.name, j.error);
		if (!j.error) refresh_storage_devices(*j.storage, a.file_index);
	}

	void do_job(job::file_priority& a, posix_disk_job& j)
	{
		j.storage->storage.set_file_priority(m_settings, a.prio, j.error);
		refresh_storage_devices(*j.storage);
	}

	bool m_abort = false;
	mutable std::mutex m_job_mutex;
	aux::disk_device_scheduler m_devices{m_job_mutex};
	aux::storage_array<posix_torrent> m_torrents;
	settings_interface const& m_settings;
	aux::disk_buffer_pool m_buffer_pool;
	counters& m_stats_counters;
	io_context& m_ios;
	aux::disk_completed_queue m_completed_jobs;
	aux::disk_io_thread_pool m_threads;
};

} // anonymous namespace

std::unique_ptr<disk_interface> posix_disk_io_constructor(
	io_context& ios, settings_interface const& sett, counters& cnt)
{
	return std::make_unique<posix_disk_io>(ios, sett, cnt);
}

} // namespace libtorrent
