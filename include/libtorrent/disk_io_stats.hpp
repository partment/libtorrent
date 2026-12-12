/*

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#pragma once

#include "libtorrent/aux_/export.hpp"

#include <cstdint>
#include <string>
#include <vector>

#define TORRENT_DISK_IO_STATS_VERSION 1

namespace libtorrent {

	struct TORRENT_EXPORT disk_job_counts
	{
		int reads = 0;
		int writes = 0;
		int hashes = 0;
		int other = 0;
	};

	// A job spanning devices appears on each device. Ages are measured with
	// a monotonic clock. An absent age or unattributable byte count is -1.
	struct TORRENT_EXPORT disk_device_stats
	{
		std::string id;
		std::string name;
		std::string type;
		disk_job_counts running;
		disk_job_counts queued;
		// Zero means the scheduler imposes no separate device limit.
		int concurrency_limit = 0;
		int hash_limit = 0;
		std::int64_t oldest_queued_us = -1;
		std::int64_t oldest_running_us = -1;
		std::string oldest_running_kind;
		std::int64_t pending_write_bytes = 0;
		bool write_limited = false;
		// Cumulative file I/O, including hash reads, excluding cache hits.
		std::int64_t bytes_read = 0;
		std::int64_t bytes_written = 0;
	};

	// Session totals count each job and pending write once. The queue time
	// and job count cover the same set of starts since session creation.
	struct TORRENT_EXPORT disk_io_stats
	{
		std::string backend;
		int io_busy = 0;
		int io_limit = 0;
		int io_configured = 0;
		int hash_busy = 0;
		int hash_limit = 0;
		int queued_jobs = 0;
		std::int64_t pending_write_bytes = 0;
		std::int64_t write_limit_bytes = 0;
		bool write_limited = false;
		std::int64_t total_queue_time_us = 0;
		std::int64_t total_jobs_started = 0;
		std::vector<disk_device_stats> devices;
	};

} // namespace libtorrent
