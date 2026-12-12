/*

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_DISK_DEVICE_SCHEDULER_HPP
#define TORRENT_DISK_DEVICE_SCHEDULER_HPP

#include "libtorrent/aux_/drive_info.hpp"
#include "libtorrent/aux_/vector.hpp"
#include "libtorrent/peer_request.hpp"
#include "libtorrent/storage_defs.hpp"
#include "libtorrent/disk_io_stats.hpp"
#include "libtorrent/time.hpp"

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/container/small_vector.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace libtorrent {

struct disk_observer;

namespace aux {

struct disk_job;

struct disk_device_layout
{
	struct device
	{
		std::string identity;
		bool rotational;
		std::string type = "unknown";
		std::set<std::string> names{};
	};

	// A volume may be backed by more than one physical device. Each file
	// refers to one volume; pad files have no volume.
	std::vector<device> devices;
	std::vector<boost::container::small_vector<int, 1>> volumes;
	aux::vector<int, file_index_t> file_volumes;
};

TORRENT_EXTRA_EXPORT disk_device_layout discover_disk_devices(filenames const& names,
	std::string const& save_path, std::string const& partfile_path,
	std::function<bool(file_index_t)> const& in_partfile, std::optional<file_index_t> file = {});
disk_device_layout initial_disk_devices(std::string const& save_path);

// The backend's job mutex serializes layout changes, dispatch and accounting.
// Filesystem queries are done before taking that mutex.
struct TORRENT_EXTRA_EXPORT disk_device_scheduler
{
	struct device
	{
		int storages = 0;
		int running = 0;
		int generic = 0;
		int write_blocks = 0;
		bool rotational = false;
		std::string id;
		std::string type = "unknown";
		std::set<std::string> names;
		disk_job_counts queued;
		std::multiset<steady_clock::time_point> waiting;
		std::int64_t pending_bytes = 0;
		std::atomic<std::int64_t> bytes_read{0};
		std::atomic<std::int64_t> bytes_written{0};
	};

	using device_set = boost::container::small_vector<device*, 1>;

	enum class kind { read, write, flush, hash, other };
	struct queued_job
	{
		steady_clock::time_point since;
		kind action;
		std::optional<peer_request> range;
	};
	struct storage;
	struct running_job
	{
		steady_clock::time_point since;
		kind action;
		device_set drives;
		bool hash_pool;
		int count = 1;
		storage const* owner = nullptr;
	};
	using activity = std::list<running_job>::iterator;

	void enqueue(storage& st, disk_job const& job);
	void trim_queued_read(storage& st, disk_job const& job);
	void dequeue(storage& st, disk_job const& job, running_job* active = nullptr);
	activity begin_job(storage& st, disk_job const& job, bool hash_pool, bool aborted = false);
	activity begin_flush(device_set const& drives);
	void end_job(activity job);
	disk_io_stats snapshot(char const* backend, int configured, int io_limit, int hash_limit,
		int write_limit, std::optional<bool> global_pressure) const;

	explicit disk_device_scheduler(std::mutex& mutex) : m_mutex(mutex) {}

	std::shared_ptr<storage> set_storage(storage_index_t index, file_storage const& files, disk_device_layout layout);
	void set_file(storage_index_t index, file_index_t file, disk_device_layout layout);
	void remove_storage(storage_index_t index);
	void set_cache_blocks(int blocks, int pressure_floor = 0)
	{
		m_cache_blocks = blocks;
		m_pressure_floor = pressure_floor;
	}

	int drives() const { return m_active_devices; }
	int thread_limit(int configured) const;
	bool can_start(device_set const& drives, bool hash, int generic_threads) const;
	void start(device_set const& drives, bool hash);
	void finish(device_set const& drives, bool hash);

	// Pin the device set across an I/O operation without allocating on dispatch.
	std::shared_ptr<device_set const> storage_devices(storage_index_t storage) const;
	device_set devices_for(storage_index_t storage, peer_request const& range) const;
	device_set devices_for(storage_index_t storage, disk_job const& job) const;

	// The caller passes back pressure from its buffer pool. With a backend
	// without a buffer pool watermark, this scheduler applies the global
	// limit itself. The completion handler releases the charge on every
	// outcome, including jobs aborted by a storage fence or shutdown.
	bool account_write(storage_index_t storage, peer_request const& range,
		std::shared_ptr<disk_observer> const& observer,
		std::function<void(storage_error const&)>& handler, bool global_pressure,
		bool use_global_limit = false);

	bool has_write_pressure() const;
	static void merge_devices(device_set& into, device_set const& from);
	static bool devices_overlap(device_set const& lhs, device_set const& rhs);

	// An earlier job that needs several devices must get a chance to acquire
	// them together. Leave work on unrelated devices eligible in this scan.
	bool can_dispatch(device_set const& drives, bool hash, int generic_threads,
		device_set& skipped) const;

private:
	friend struct disk_copy_stats;
	struct volume
	{
		device_set devices;
		int files = 0;
	};

public:
	struct storage
	{
		explicit storage(disk_device_scheduler& s) : scheduler(s) {}
		disk_device_scheduler& scheduler;
		file_storage const* files = nullptr;
		std::shared_ptr<device_set const> devices;
		std::vector<volume> volumes;
		// Empty when every file uses the first volume.
		aux::vector<int, file_index_t> file_volumes;
		std::list<peer_request> pending;
		std::map<disk_job const*, queued_job> queued;
	};

private:
	struct waiter
	{
		std::weak_ptr<storage> torrent;
		std::weak_ptr<disk_observer> observer;
		peer_request range;
		bool use_global_limit;
	};

	static std::optional<peer_request> job_range(file_storage const& files, disk_job const& job);
	static device_set account_queued(storage const& st, queued_job const& job, int delta);
	static void account_pending(storage const& st, peer_request const& range, int delta);
	static void account_layout(storage const& st, int delta);
	static device_set devices_for(storage const& st, peer_request const& range,
		file_index_t remap = file_index_t{-1}, int new_volume = -1);
	device_set register_devices(std::vector<disk_device_layout::device> const& devices);
	void update_active_devices(device_set const& drives, int delta);
	void replace_devices(storage& st, std::shared_ptr<device_set const> devices);
	void account_blocks(device_set const& drives, int delta);
	std::int64_t shared_write_blocks(int reserve) const;
	bool write_limited(device_set const& drives, bool use_global_limit) const;
	static bool device_limited(device const& drive, int reserve, std::int64_t shared);
	bool global_limit_reached() const { return m_write_blocks >= std::max(1, m_cache_blocks); }
	std::vector<std::weak_ptr<disk_observer>> ready_writers();

	std::mutex& m_mutex;
	// A layout can change while the job that moved it still holds a permit.
	std::map<std::string, device> m_devices;
	std::map<storage_index_t, std::shared_ptr<storage>> m_storages;
	std::vector<waiter> m_waiters;
	std::list<running_job> m_running;
	int m_queued_jobs = 0;
	std::int64_t m_pending_bytes = 0;
	std::int64_t m_queue_time_us = 0;
	std::int64_t m_jobs_started = 0;
	int m_active_devices = 0;
	// Active devices with no regular job running.
	int m_idle_devices = 0;
	int m_generic_jobs = 0;
	int m_write_blocks = 0;
	int m_cache_blocks = 0;
	int m_pressure_floor = 0;
};

// Layout changes are fenced against file I/O. Only the byte counters
// are shared with snapshots. Record each completed transfer, even if a
// later system call fails the request.
struct TORRENT_EXTRA_EXPORT file_io_stats
{
	file_io_stats(disk_device_scheduler::storage const* st, file_index_t file);
	void read(std::int64_t bytes) const;
	void write(std::int64_t bytes) const;

protected:
	file_io_stats() = default;
	disk_device_scheduler::device_set const* read_devices = nullptr;
	disk_device_scheduler::device_set const* write_devices = nullptr;
};

// A copy can write to a new volume before the storage is remapped. Resolve
// its two paths on the worker and reuse volume lookups throughout the move.
struct disk_copy_stats : file_io_stats
{
	explicit disk_copy_stats(disk_device_scheduler::storage const* st) : m_storage(st) {}
	void set_paths(std::string const& source, std::string const& destination);
	disk_copy_stats(disk_copy_stats const&) = delete;
	disk_copy_stats& operator=(disk_copy_stats const&) = delete;
	void copied(std::int64_t bytes) const { read(bytes); write(bytes); }

private:
	disk_device_scheduler::storage const* m_storage;
	drive_id_cache m_cache;
	disk_device_scheduler::device_set m_source;
	disk_device_scheduler::device_set m_destination;
};

} // namespace aux
} // namespace libtorrent

#endif
