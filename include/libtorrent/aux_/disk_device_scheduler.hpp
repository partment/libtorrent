/*

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_DISK_DEVICE_SCHEDULER_HPP
#define TORRENT_DISK_DEVICE_SCHEDULER_HPP

#include "libtorrent/aux_/vector.hpp"
#include "libtorrent/peer_request.hpp"
#include "libtorrent/storage_defs.hpp"

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/container/small_vector.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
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
	};

	using device_set = boost::container::small_vector<device*, 1>;

	explicit disk_device_scheduler(std::mutex& mutex) : m_mutex(mutex) {}

	void set_storage(storage_index_t index, file_storage const& files, disk_device_layout layout);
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
	struct volume
	{
		device_set devices;
		int files = 0;
	};

	struct storage
	{
		file_storage const* files = nullptr;
		std::shared_ptr<device_set const> devices;
		std::vector<volume> volumes;
		// Empty when every file uses the first volume.
		aux::vector<int, file_index_t> file_volumes;
		std::list<peer_request> pending;
	};

	struct waiter
	{
		std::weak_ptr<storage> torrent;
		std::weak_ptr<disk_observer> observer;
		peer_request range;
		bool use_global_limit;
	};

	static device_set devices_for(storage const& st, peer_request const& range,
		file_index_t remap = file_index_t{-1}, int new_volume = -1);
	device_set register_devices(std::vector<disk_device_layout::device> const& devices);
	void update_active_devices(device_set const& drives, int delta);
	void replace_devices(storage& st, std::shared_ptr<device_set const> devices);
	void account_blocks(device_set const& drives, int delta);
	std::int64_t shared_write_blocks(int reserve) const;
	bool write_limited(device_set const& drives, bool use_global_limit) const;
	std::vector<std::weak_ptr<disk_observer>> ready_writers();

	std::mutex& m_mutex;
	// A layout can change while the job that moved it still holds a permit.
	std::map<std::string, device> m_devices;
	std::map<storage_index_t, std::shared_ptr<storage>> m_storages;
	std::vector<waiter> m_waiters;
	int m_active_devices = 0;
	// Active devices with no regular job running.
	int m_idle_devices = 0;
	int m_generic_jobs = 0;
	int m_write_blocks = 0;
	int m_cache_blocks = 0;
	int m_pressure_floor = 0;
};

} // namespace aux
} // namespace libtorrent

#endif
