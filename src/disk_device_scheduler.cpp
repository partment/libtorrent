/*

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/disk_device_scheduler.hpp"
#include "libtorrent/aux_/disk_job.hpp"
#include "libtorrent/aux_/drive_info.hpp"
#include "libtorrent/aux_/scope_end.hpp"
#include "libtorrent/disk_observer.hpp"
#include "libtorrent/file_storage.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/hex.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>

namespace libtorrent::aux {
namespace {

void add_device(disk_device_scheduler::device_set& drives, disk_device_scheduler::device* const drive)
{
	if (drive && std::find(drives.begin(), drives.end(), drive) == drives.end())
		drives.push_back(drive);
}

constexpr int hdd_queue_depth = 2;

using kind = disk_device_scheduler::kind;

kind job_kind(disk_job const& job)
{
	switch (job.get_type())
	{
		case job_action_t::read:
		case job_action_t::partial_read: return kind::read;
		case job_action_t::write: return kind::write;
		case job_action_t::hash:
		case job_action_t::hash2: return kind::hash;
		default: return kind::other;
	}
}

int& count(disk_job_counts& counts, kind const k)
{
	switch (k)
	{
		case kind::read: return counts.reads;
		case kind::write:
		case kind::flush: return counts.writes;
		case kind::hash: return counts.hashes;
		default: return counts.other;
	}
}

char const* kind_name(kind const k)
{
	switch (k)
	{
		case kind::read: return "read";
		case kind::write: return "write";
		case kind::flush: return "flush";
		case kind::hash: return "hash";
		default: return "other";
	}
}

std::string public_id(std::string const& id)
{
	if (id.empty()) return "unknown";
	// Fallback identities may contain a UNC share or a mount source.
	if (id.find_first_of("/\\@") == std::string::npos || id.compare(0, 12, "device:/sys/") == 0)
		return id;
	return "volume:" + aux::to_hex(hasher(id).final());
}
} // anonymous namespace

disk_device_layout initial_disk_devices(std::string const& save_path)
{
	disk_device_layout layout;
	drive_id_cache volume_cache;
	auto& volume = layout.volumes.emplace_back();
	for (auto const& identity : get_drive_ids(save_path, volume_cache))
	{
		volume.push_back(int(layout.devices.size()));
		layout.devices.push_back({identity, false, "unknown", volume_cache.names[identity]});
	}
	return layout;
}

disk_device_layout discover_disk_devices(filenames const& names,
	std::string const& save_path, std::string const& partfile_path,
	std::function<bool(file_index_t)> const& in_partfile, std::optional<file_index_t> const file)
{
	disk_device_layout layout;
	drive_id_cache volume_cache;
	std::map<std::vector<std::string> const*, int> volumes;
	std::map<std::string, int> devices;
	auto const add_path = [&](std::string const& path) {
		auto const& identities = get_drive_ids(path, volume_cache, true);
		auto const [volume, added] = volumes.try_emplace(&identities, int(layout.volumes.size()));
		if (!added) return volume->second;

		auto& drives = layout.volumes.emplace_back();
		// Jobs on a spanned volume would all share the slowest device's limit.
		// Apply the HDD depth only when we can identify a single local HDD.
		auto const info = identities.size() == 1 ? get_drive_info(path) : drive_info::unknown;
		bool const rotational = info == drive_info::spinning;
		char const* const type = rotational ? "hdd" : info == drive_info::remote ? "remote"
			: info == drive_info::ssd_disk || info == drive_info::ssd_dax ? "ssd" : "unknown";
		for (auto const& identity : identities)
		{
			auto const [device, inserted] = devices.try_emplace(identity, int(layout.devices.size()));
			if (inserted) layout.devices.push_back({identity, rotational, type});
			auto& entry = layout.devices[std::size_t(device->second)];
			entry.rotational |= rotational;
			if (entry.type == "unknown") entry.type = type;
			entry.names = volume_cache.names[identity];
			drives.push_back(device->second);
		}
		return volume->second;
	};
	if (file)
	{
		if (*file >= file_index_t{0} && *file < names.end_file() && !names.pad_file_at(*file))
			add_path(in_partfile(*file) ? partfile_path : names.file_path(*file, save_path));
		return layout;
	}

	add_path(save_path);
	int partfile = -1;
	layout.file_volumes.resize(names.num_files(), -1);
	for (auto const index : names.file_range())
	{
		if (names.pad_file_at(index)) continue;
		if (in_partfile(index))
		{
			if (partfile < 0) partfile = add_path(partfile_path);
			layout.file_volumes[index] = partfile;
		}
		else
		{
			layout.file_volumes[index] = add_path(names.file_path(index, save_path));
		}
	}
	return layout;
}

disk_device_scheduler::device_set disk_device_scheduler::register_devices(
	std::vector<disk_device_layout::device> const& devices)
{
	device_set ret;
	ret.reserve(devices.size());
	for (auto const& info : devices)
	{
		auto& drive = m_devices[info.identity];
		drive.rotational |= info.rotational;
		if (drive.id.empty()) drive.id = public_id(info.identity);
		if (info.type != "unknown") drive.type = info.type;
		drive.names.insert(info.names.begin(), info.names.end());
		ret.push_back(&drive);
	}
	return ret;
}

void disk_device_scheduler::update_active_devices(device_set const& drives, int const delta)
{
	for (auto* const drive : drives)
	{
		bool const was_active = drive->storages != 0;
		drive->storages += delta;
		TORRENT_ASSERT(drive->storages >= 0);
		int const change = int(drive->storages != 0) - int(was_active);
		m_active_devices += change;
		if (drive->generic == 0) m_idle_devices += change;
	}
}

void disk_device_scheduler::replace_devices(storage& st, std::shared_ptr<device_set const> devices)
{
	update_active_devices(*devices, 1);
	if (st.devices) update_active_devices(*st.devices, -1);
	st.devices = std::move(devices);
}

std::shared_ptr<disk_device_scheduler::storage> disk_device_scheduler::set_storage(storage_index_t const index,
	file_storage const& files, disk_device_layout layout)
{
	TORRENT_ASSERT(!layout.volumes.empty());
	if (layout.volumes.empty()) return {};

	storage next(*this);
	next.files = &files;
	auto const by_index = register_devices(layout.devices);
	next.volumes.reserve(layout.volumes.size());
	for (auto const& indices : layout.volumes)
	{
		auto& vol = next.volumes.emplace_back();
		for (auto const d : indices) vol.devices.push_back(by_index[std::size_t(d)]);
	}

	auto devices = std::make_shared<device_set>();
	if (by_index.size() == 1 || next.volumes.size() == 1 || layout.file_volumes.empty())
	{
		next.volumes.resize(1);
		// Count non-pad files if a later rename introduces another volume.
		next.volumes.front().files = -1;
	}
	else
	{
		for (int const v : layout.file_volumes)
			if (v >= 0) ++next.volumes[std::size_t(v)].files;
		for (auto const& vol : next.volumes)
			if (vol.files > 0) merge_devices(*devices, vol.devices);
		next.file_volumes = std::move(layout.file_volumes);
	}
	if (devices->empty()) *devices = next.volumes.front().devices;
	next.devices = devices;

	auto& entry = m_storages[index];
	if (!entry) entry = std::make_shared<storage>(*this);

	// Writes behind a fence are already counted. Reassign them before the
	// fence reposts them to the cache or to a worker.
	std::map<device*, int> change;
	for (auto const& range : entry->pending)
	{
		for (auto* const drive : devices_for(*entry, range)) --change[drive];
		for (auto* const drive : devices_for(next, range)) ++change[drive];
	}
	for (auto const& e : change) e.first->write_blocks += e.second;
	account_layout(*entry, -1);
	replace_devices(*entry, std::move(devices));
	entry->files = next.files;
	entry->volumes = std::move(next.volumes);
	entry->file_volumes = std::move(next.file_volumes);
	account_layout(*entry, 1);
	return entry;
}

void disk_device_scheduler::set_file(storage_index_t const index, file_index_t const file,
	disk_device_layout layout)
{
	auto const i = m_storages.find(index);
	if (i == m_storages.end() || layout.devices.empty()) return;
	auto& st = *i->second;
	int const from = st.file_volumes.empty() ? 0 : st.file_volumes[file];
	TORRENT_ASSERT(from >= 0);
	auto target = register_devices(layout.devices);
	if (target == st.volumes[std::size_t(from)].devices) return;

	auto const existing = std::find_if(st.volumes.begin(), st.volumes.end(),
		[&](volume const& vol) { return vol.devices == target; });
	int const to = int(existing - st.volumes.begin());
	if (existing == st.volumes.end()) st.volumes.push_back({std::move(target), 0});

	auto& origin = st.volumes[std::size_t(from)];
	if (origin.files < 0)
	{
		origin.files = 0;
		for (auto const f : st.files->file_range())
			if (!st.files->pad_file_at(f)) ++origin.files;
	}
	auto devices = std::make_shared<device_set>();
	for (int v = 0; v < int(st.volumes.size()); ++v)
	{
		auto const& vol = st.volumes[std::size_t(v)];
		if (vol.files - (v == from) + (v == to) > 0) merge_devices(*devices, vol.devices);
	}

	std::map<device*, int> change;
	for (auto const& range : st.pending)
	{
		for (auto* const drive : devices_for(st, range)) --change[drive];
		for (auto* const drive : devices_for(st, range, file, to)) ++change[drive];
	}

	account_layout(st, -1);
	if (st.file_volumes.empty()) st.file_volumes.resize(st.files->num_files(), 0);
	st.file_volumes[file] = to;
	--origin.files;
	++st.volumes[std::size_t(to)].files;
	for (auto const& e : change) e.first->write_blocks += e.second;
	replace_devices(st, std::move(devices));
	account_layout(st, 1);
}

void disk_device_scheduler::remove_storage(storage_index_t const index)
{
	auto const i = m_storages.find(index);
	if (i == m_storages.end()) return;
	// Outstanding completions still release their charges using this layout.
	if (i->second && i->second->devices) update_active_devices(*i->second->devices, -1);
	m_storages.erase(i);
}

int disk_device_scheduler::thread_limit(int const configured) const
{
	return configured > 0 ? std::max(configured, m_active_devices) : 0;
}

bool disk_device_scheduler::can_start(device_set const& drives, bool const hash,
	int const generic_threads) const
{
	bool const multi_disk = m_active_devices > 1 && generic_threads > 0;
	if (drives.empty() || (!multi_disk && !hash)) return true;
	for (auto const* const drive : drives)
	{
		if (!drive->rotational) continue;
		// Multiple hash readers cause seeks even with only one disk.
		// A job spanning disks also occupies the hash slot on secondary disks.
		if (hash && drive->running > drive->generic) return false;
		if (multi_disk && drive->running >= hdd_queue_depth) return false;
	}
	if (hash) return true;

	// Even a job spanning several devices uses just one worker. Charge it
	// to its first device for reservations, and to all of them for depth.
	auto const* const first = drives.front();
	int const reserved = m_idle_devices - int(first->storages != 0 && first->generic == 0);
	return m_generic_jobs + reserved < generic_threads;
}

bool disk_device_scheduler::can_dispatch(device_set const& drives, bool const hash,
	int const generic_threads, device_set& skipped) const
{
	if (!devices_overlap(skipped, drives) && can_start(drives, hash, generic_threads)) return true;
	if (drives.size() > 1) merge_devices(skipped, drives);
	return false;
}

void disk_device_scheduler::start(device_set const& drives, bool const hash)
{
	for (auto* const drive : drives) ++drive->running;
	if (!hash && !drives.empty())
	{
		auto& drive = *drives.front();
		if (drive.generic++ == 0 && drive.storages != 0) --m_idle_devices;
		++m_generic_jobs;
	}
}

void disk_device_scheduler::finish(device_set const& drives, bool const hash)
{
	for (auto* const drive : drives)
	{
		TORRENT_ASSERT(drive->running > 0);
		--drive->running;
	}
	if (!hash && !drives.empty())
	{
		auto& drive = *drives.front();
		TORRENT_ASSERT(drive.generic > 0 && m_generic_jobs > 0);
		if (--drive.generic == 0 && drive.storages != 0) ++m_idle_devices;
		--m_generic_jobs;
	}
}

void disk_device_scheduler::merge_devices(device_set& into, device_set const& from)
{
	for (auto* const drive : from) add_device(into, drive);
}

bool disk_device_scheduler::devices_overlap(device_set const& lhs, device_set const& rhs)
{
	return std::any_of(lhs.begin(), lhs.end(), [&](auto const* const drive) {
		return std::find(rhs.begin(), rhs.end(), drive) != rhs.end();
	});
}

disk_device_scheduler::device_set disk_device_scheduler::devices_for(
	storage const& st, peer_request const& range, file_index_t const remap, int const new_volume)
{
	if (st.file_volumes.empty() && new_volume < 0) return *st.devices;

	device_set drives;
	auto const& files = *st.files;
	std::int64_t const start = std::int64_t(static_cast<int>(range.piece)) * files.piece_length() + range.start;
	if (range.length <= 0 || start < 0 || start >= files.total_size()) return drives;
	for (auto f = files.file_index_at_offset(start); f < files.end_file(); ++f)
	{
		if (files.file_offset(f) >= start + range.length) break;
		if (files.pad_file_at(f) || files.file_size(f) == 0) continue;
		int const vol = f == remap ? new_volume : st.file_volumes.empty() ? 0 : st.file_volumes[f];
		if (vol >= 0) merge_devices(drives, st.volumes[std::size_t(vol)].devices);
	}
	return drives;
}

std::shared_ptr<disk_device_scheduler::device_set const> disk_device_scheduler::storage_devices(
	storage_index_t const index) const
{
	auto const i = m_storages.find(index);
	return i == m_storages.end() ? nullptr : i->second->devices;
}

disk_device_scheduler::device_set disk_device_scheduler::devices_for(
	storage_index_t const index, peer_request const& range) const
{
	auto const i = m_storages.find(index);
	return i == m_storages.end() ? device_set{} : devices_for(*i->second, range);
}

disk_device_scheduler::device_set disk_device_scheduler::devices_for(
	storage_index_t const index, disk_job const& job) const
{
	if (job.flags & disk_job::aborted) return {};
	auto const i = m_storages.find(index);
	if (i == m_storages.end()) return {};
	auto const& st = *i->second;
	if (st.file_volumes.empty()) return *st.devices;

	auto const range = job_range(*st.files, job);
	return range ? devices_for(st, *range) : *st.devices;
}

std::optional<peer_request> disk_device_scheduler::job_range(file_storage const& files, disk_job const& job)
{
	return std::visit([&](auto const& a) -> std::optional<peer_request> {
		using action = std::decay_t<decltype(a)>;
		if constexpr (std::is_same_v<action, job::read>
			|| std::is_same_v<action, job::partial_read> || std::is_same_v<action, job::write>)
			return peer_request{a.piece, a.offset, a.buffer_size};
		else if constexpr (std::is_same_v<action, job::hash>)
		{
			int const size = job.flags & disk_interface::v1_hash
				? files.piece_size(a.piece) : files.piece_size2(a.piece);
			return peer_request{a.piece, 0, size};
		}
		else if constexpr (std::is_same_v<action, job::hash2>)
		{
			int const size = std::min(default_block_size, files.piece_size2(a.piece) - a.offset);
			return peer_request{a.piece, a.offset, size};
		}
		else
			return {};
	}, job.action);
}

namespace {
void account_transfer(disk_device_scheduler::device_set const& targets, std::int64_t const bytes, bool const write)
{
	if (bytes <= 0) return;
	for (auto* const drive : targets)
	{
		auto& counter = write ? drive->bytes_written : drive->bytes_read;
		// A spanned volume doesn't tell us which disk handled this file range.
		// Keep -1 sticky even when another volume shares the same disk.
		auto value = counter.load(std::memory_order_relaxed);
		while (value >= 0 && !counter.compare_exchange_weak(value,
			targets.size() == 1 ? value + bytes : -1, std::memory_order_relaxed)) {}
	}
}
} // anonymous namespace

file_io_stats::file_io_stats(disk_device_scheduler::storage const* const st, file_index_t const file)
{
	// Standalone storage instances may have no device map.
	if (!st || st->files->pad_file_at(file)) return;
	int const index = st->file_volumes.empty() ? 0 : st->file_volumes[file];
	read_devices = write_devices = &st->volumes[std::size_t(index)].devices;
}

void file_io_stats::read(std::int64_t const bytes) const
{
	if (read_devices) account_transfer(*read_devices, bytes, false);
}

void file_io_stats::write(std::int64_t const bytes) const
{
	if (write_devices) account_transfer(*write_devices, bytes, true);
}

void disk_copy_stats::set_paths(std::string const& source, std::string const& destination)
{
	if (!m_storage) return;
	auto const layout = [&](std::string const& path) {
		std::vector<disk_device_layout::device> devices;
		for (auto const& id : get_drive_ids(path, m_cache, true))
			devices.push_back({id, false, "unknown", m_cache.names[id]});
		return devices;
	};
	auto const from = layout(source);
	auto const to = layout(destination);
	auto& scheduler = m_storage->scheduler;
	std::lock_guard<std::mutex> lock(scheduler.m_mutex);
	m_source = scheduler.register_devices(from);
	m_destination = scheduler.register_devices(to);
	read_devices = &m_source;
	write_devices = &m_destination;

	// The fence owns this worker. Show both ends of the transfer without
	// changing the dispatch permits or creating a second busy worker.
	for (auto& job : scheduler.m_running)
	{
		if (job.owner != m_storage || job.action != disk_device_scheduler::kind::other) continue;
		disk_device_scheduler::merge_devices(job.drives, m_source);
		disk_device_scheduler::merge_devices(job.drives, m_destination);
	}
}

void disk_device_scheduler::account_pending(storage const& st, peer_request const& range, int const delta)
{
	auto const& files = *st.files;
	auto const start = std::int64_t(int(range.piece)) * files.piece_length() + range.start;
	auto const end = start + range.length;
	for (auto f = files.file_index_at_offset(start); f < files.end_file(); ++f)
	{
		auto const offset = files.file_offset(f);
		if (offset >= end) break;
		if (files.pad_file_at(f)) continue;
		auto const bytes = std::min(end, offset + files.file_size(f)) - std::max(start, offset);
		int const index = st.file_volumes.empty() ? 0 : st.file_volumes[f];
		for (auto* const drive : st.volumes[std::size_t(index)].devices)
			drive->pending_bytes += bytes * delta;
	}
}

disk_device_scheduler::device_set disk_device_scheduler::account_queued(
	storage const& st, queued_job const& job, int const delta)
{
	auto drives = job.range ? devices_for(st, *job.range) : *st.devices;
	for (auto* const drive : drives)
	{
		count(drive->queued, job.action) += delta;
		if (delta > 0) drive->waiting.insert(job.since);
		else drive->waiting.erase(drive->waiting.find(job.since));
	}
	return drives;
}

// Remap only this storage's outstanding work, preserving the original
// enqueue time across moves, priority changes and renames.
void disk_device_scheduler::account_layout(storage const& st, int const delta)
{
	for (auto const& range : st.pending) account_pending(st, range, delta);
	for (auto const& item : st.queued) account_queued(st, item.second, delta);
}

void disk_device_scheduler::enqueue(storage& st, disk_job const& job)
{
	auto const [i, inserted] = st.queued.emplace(&job, queued_job{
		steady_clock::now(), job_kind(job), job_range(*st.files, job)});
	TORRENT_ASSERT(inserted);
	account_queued(st, i->second, 1);
	++m_queued_jobs;
}

// A fenced read can turn into a partial read when the preceding writes
// reach the cache. Keep its original queue time and global position.
void disk_device_scheduler::trim_queued_read(storage& st, disk_job const& job)
{
	TORRENT_ASSERT(job.get_type() == job_action_t::partial_read);
	auto const i = st.queued.find(&job);
	TORRENT_ASSERT(i != st.queued.end());
	auto& queued = i->second;
	account_queued(st, queued, -1);
	queued.range = job_range(*st.files, job);
	account_queued(st, queued, 1);
}

void disk_device_scheduler::dequeue(storage& st, disk_job const& job, running_job* const active)
{
	auto const i = st.queued.find(&job);
	TORRENT_ASSERT(i != st.queued.end());
	auto drives = account_queued(st, i->second, -1);
	if (active)
	{
		if (active->count == 0) active->drives = std::move(drives);
		++active->count;
		m_queue_time_us += total_microseconds(active->since - i->second.since);
		++m_jobs_started;
	}
	st.queued.erase(i);
	--m_queued_jobs;
}

disk_device_scheduler::activity disk_device_scheduler::begin_job(storage& st,
	disk_job const& job, bool const hash_pool, bool const aborted)
{
	if (job.flags & disk_job::aborted) return m_running.end();
	if (aborted)
	{
		dequeue(st, job);
		return m_running.end();
	}
	auto active = m_running.insert(m_running.end(), {steady_clock::now(), job_kind(job), {}, hash_pool, 0, &st});
	dequeue(st, job, &*active);
	return active;
}

disk_device_scheduler::activity disk_device_scheduler::begin_flush(device_set const& drives)
{
	// Cache blocks become one writeback operation here. They never waited
	// in a worker queue, so they have no queue-time sample.
	return m_running.insert(m_running.end(), {steady_clock::now(), kind::flush, drives, false});
}

void disk_device_scheduler::end_job(activity job)
{
	if (job != m_running.end()) m_running.erase(job);
}

disk_io_stats disk_device_scheduler::snapshot(char const* const backend, int const configured,
	int const io_limit, int const hash_limit, int const write_limit, std::optional<bool> const global_pressure) const
{
	disk_io_stats ret;
	ret.backend = backend;
	ret.io_configured = configured;
	ret.io_limit = io_limit;
	ret.hash_limit = hash_limit;
	ret.queued_jobs = m_queued_jobs;
	ret.pending_write_bytes = m_pending_bytes;
	ret.write_limit_bytes = write_limit;
	ret.write_limited = global_pressure.value_or(global_limit_reached());
	ret.total_queue_time_us = m_queue_time_us;
	ret.total_jobs_started = m_jobs_started;
	auto const now = steady_clock::now();
	for (auto const& job : m_running)
	{
		if (job.hash_pool) ++ret.hash_busy;
		else if (io_limit > 0) ++ret.io_busy;
	}

	bool const check_pressure = m_active_devices > 1 && m_write_blocks > m_pressure_floor;
	int const reserve = check_pressure ? std::max(1, m_cache_blocks / 2 / m_active_devices) : 0;
	auto const shared = check_pressure ? shared_write_blocks(reserve) : 0;
	ret.devices.reserve(std::size_t(m_active_devices));
	for (auto const& entry : m_devices)
	{
		auto const& drive = entry.second;
		disk_device_stats row;
		for (auto const& job : m_running)
		{
			if (std::find(job.drives.begin(), job.drives.end(), &drive) == job.drives.end()) continue;
			count(row.running, job.action) += job.count;
			if (row.oldest_running_us >= 0) continue;
			row.oldest_running_us = total_microseconds(now - job.since);
			row.oldest_running_kind = kind_name(job.action);
		}
		if (!drive.storages && drive.waiting.empty() && row.oldest_running_us < 0 && !drive.write_blocks)
			continue;
		row.id = drive.id;
		for (auto const& name : drive.names)
		{
			if (!row.name.empty()) row.name += ", ";
			row.name += name;
		}
		if (row.name.empty()) row.name = row.id;
		row.type = drive.rotational ? "hdd" : drive.type;
		if (drive.rotational && m_active_devices > 1 && io_limit > 0)
			row.concurrency_limit = hdd_queue_depth;
		if (drive.rotational && hash_limit > 0) row.hash_limit = 1;
		row.queued = drive.queued;
		if (!drive.waiting.empty()) row.oldest_queued_us = total_microseconds(now - *drive.waiting.begin());
		row.pending_write_bytes = drive.pending_bytes;
		row.write_limited = check_pressure && device_limited(drive, reserve, shared);
		row.bytes_read = drive.bytes_read.load(std::memory_order_relaxed);
		row.bytes_written = drive.bytes_written.load(std::memory_order_relaxed);
		ret.devices.push_back(std::move(row));
	}
	return ret;
}

void disk_device_scheduler::account_blocks(device_set const& drives, int const delta)
{
	// A block straddling a device boundary counts against both devices,
	// but its buffer is only counted once against the global watermark.
	for (auto* const drive : drives)
	{
		drive->write_blocks += delta;
		TORRENT_ASSERT(drive->write_blocks >= 0);
	}
	m_write_blocks += delta;
	TORRENT_ASSERT(m_write_blocks >= 0);
}

std::int64_t disk_device_scheduler::shared_write_blocks(int const reserve) const
{
	std::int64_t shared = m_cache_blocks;
	for (auto const& entry : m_devices)
	{
		auto const& drive = entry.second;
		if (drive.storages != 0) shared -= std::max(reserve, drive.write_blocks);
	}
	return shared;
}

bool disk_device_scheduler::device_limited(device const& drive, int const reserve, std::int64_t const shared)
{
	auto const allowed = shared + (drive.storages != 0 ? std::max(reserve, drive.write_blocks) : 0);
	return drive.write_blocks >= std::max<std::int64_t>(1, allowed);
}

bool disk_device_scheduler::has_write_pressure() const
{
	if (m_active_devices <= 1 || m_write_blocks <= m_pressure_floor) return false;
	int const reserve = std::max(1, m_cache_blocks / 2 / m_active_devices);
	auto const shared = shared_write_blocks(reserve);
	return std::any_of(m_devices.begin(), m_devices.end(), [&](auto const& entry) {
		auto const& drive = entry.second;
		return drive.storages != 0 && device_limited(drive, reserve, shared);
	});
}

bool disk_device_scheduler::write_limited(device_set const& drives, bool const use_global_limit) const
{
	if (use_global_limit && global_limit_reached()) return true;
	// A flush at the backend's low watermark must release device back pressure.
	if (m_active_devices <= 1 || m_write_blocks <= m_pressure_floor) return false;

	// Keep half the cache shareable and reserve the other half across devices.
	int const reserve = std::max(1, m_cache_blocks / 2 / m_active_devices);
	auto const shared = shared_write_blocks(reserve);
	for (auto const* const drive : drives)
	{
		if (device_limited(*drive, reserve, shared)) return true;
	}
	return false;
}

bool disk_device_scheduler::account_write(storage_index_t const index, peer_request const& range,
	std::shared_ptr<disk_observer> const& observer,
	std::function<void(storage_error const&)>& handler, bool const global_pressure,
	bool const use_global_limit)
{
	auto const i = m_storages.find(index);
	if (i == m_storages.end()) return global_pressure;
	auto const st = i->second;
	auto const drives = devices_for(*st, range);
	auto const pending = st->pending.insert(st->pending.end(), range);
	account_blocks(drives, 1);
	account_pending(*st, range, 1);
	m_pending_bytes += range.length;
	auto rollback = scope_end([&] {
		st->pending.erase(pending);
		account_blocks(drives, -1);
		account_pending(*st, range, -1);
		m_pending_bytes -= range.length;
	});
	bool const limited = write_limited(drives, use_global_limit);
	std::function<void(storage_error const&)> complete =
		[this, st, pending, handler = std::move(handler)](storage_error const& error) {
			std::vector<std::weak_ptr<disk_observer>> ready;
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				account_blocks(devices_for(*st, *pending), -1);
				account_pending(*st, *pending, -1);
				m_pending_bytes -= pending->length;
				st->pending.erase(pending);
				ready = ready_writers();
			}
			if (handler) handler(error);
			for (auto const& weak : ready)
				if (auto const o = weak.lock()) o->on_disk();
		};
	if (limited && !global_pressure && observer)
		m_waiters.push_back({st, observer, range, use_global_limit});
	handler = std::move(complete);
	rollback.disarm();
	return global_pressure || limited;
}

std::vector<std::weak_ptr<disk_observer>> disk_device_scheduler::ready_writers()
{
	std::vector<std::weak_ptr<disk_observer>> ready;
	auto const end = std::remove_if(m_waiters.begin(), m_waiters.end(), [&](waiter const& w) {
		auto const st = w.torrent.lock();
		if (!st || w.observer.expired()) return true;
		if (write_limited(devices_for(*st, w.range), w.use_global_limit)) return false;
		ready.push_back(w.observer);
		return true;
	});
	m_waiters.erase(end, m_waiters.end());
	return ready;
}

} // namespace libtorrent::aux
