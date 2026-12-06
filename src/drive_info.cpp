/*

Copyright (c) 2022, Arvid Norberg
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

    * Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
    * Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in
      the documentation and/or other materials provided with the distribution.
    * Neither the name of the author nor the names of its
      contributors may be used to endorse or promote products derived
      from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.

*/

#include "libtorrent/config.hpp"
#include "libtorrent/aux_/drive_info.hpp"
#include "libtorrent/aux_/path.hpp"

#include <string>
#include <string_view>
#include <optional>
#include <cstdint>
#include <type_traits>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cwchar>
#include <memory>
#include <utility>
#include <vector>

#if defined __APPLE__
#include <sys/mount.h>
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/storage/IOMedia.h>
#include "libtorrent/aux_/scope_end.hpp"
#endif
#endif

#ifdef TORRENT_LINUX
#include <sys/vfs.h>
#include <dirent.h>
#if !defined TORRENT_ANDROID || __ANDROID_API__ >= 21
#include <mntent.h>
#endif
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/sysmacros.h> // for major()/minor()
#include <fcntl.h>
#include <unistd.h>

#include "libtorrent/aux_/file_descriptor.hpp"

namespace {

bool stat_existing(std::string& path, struct stat& st)
{
	path = lt::complete(path);
	while (::stat(path.c_str(), &st) != 0)
	{
		if (!lt::has_parent_path(path)) return false;
		path = lt::parent_path(path);
	}
	return true;
}

std::string device_number(dev_t const dev)
{
	return std::to_string(major(dev)) + ":" + std::to_string(minor(dev));
}

// Anonymous device numbers can differ across datasets on the same filesystem.
std::string mount_source(std::string const& path)
{
#if defined TORRENT_ANDROID && __ANDROID_API__ < 21
	TORRENT_UNUSED(path);
	return {};
#else
	std::unique_ptr<char, decltype(&std::free)> const resolved(
		::realpath(path.c_str(), nullptr), &std::free);
	if (!resolved) return {};
	std::string_view const actual(resolved.get());
	std::unique_ptr<FILE, decltype(&::endmntent)> const mounts(
		::setmntent("/proc/self/mounts", "r"), &::endmntent);
	if (!mounts) return {};

	std::size_t longest = 0;
	std::string type;
	std::string source;
	std::array<char, 8192> buffer;
	struct mntent entry{};
	while (::getmntent_r(mounts.get(), &entry, buffer.data(), int(buffer.size())))
	{
		std::string_view const dir(entry.mnt_dir);
		if (dir.size() < longest || actual.compare(0, dir.size(), dir) != 0) continue;
		if (dir != "/" && actual.size() > dir.size() && actual[dir.size()] != '/') continue;
		longest = dir.size();
		type = entry.mnt_type;
		source = entry.mnt_fsname;
	}
	if (type == "zfs") return "zfs:" + source.substr(0, source.find('/'));
	if (type != "btrfs") return {};
	std::unique_ptr<char, decltype(&std::free)> const device(
		::realpath(source.c_str(), nullptr), &std::free);
	return "btrfs:" + (device ? std::string(device.get()) : source);
#endif
}

std::string whole_block_device(std::string const& sysfs_path)
{
	std::unique_ptr<char, decltype(&std::free)> const resolved(
		::realpath(sysfs_path.c_str(), nullptr), &std::free);
	if (!resolved) return {};
	std::string path = resolved.get();
	if (::access((path + "/partition").c_str(), F_OK) == 0)
		path = lt::parent_path(path);
	return path;
}

void physical_disks(std::string const& path, std::vector<std::string>& disks)
{
	if (path.empty()) return;
	auto const before = disks.size();
	auto const slaves = path + "/slaves";
	auto const close = [](DIR* dir) { ::closedir(dir); };
	std::unique_ptr<DIR, decltype(close)> dir(::opendir(slaves.c_str()), close);
	if (dir)
	{
		while (auto const* entry = ::readdir(dir.get()))
		{
			if (entry->d_name[0] == '.') continue;
			physical_disks(whole_block_device(slaves + "/" + entry->d_name), disks);
		}
	}
	if (before == disks.size()) disks.push_back("device:" + path);
}

std::optional<bool> read_device_flag(std::string const& path)
{
	lt::aux::file_descriptor const f = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	char flag = 0;
	if (f.fd() < 0 || ::read(f.fd(), &flag, 1) != 1 || (flag != '0' && flag != '1')) return {};
	return flag == '1';
}
}

#elif defined TORRENT_WINDOWS && !defined TORRENT_WINRT

#include "libtorrent/aux_/windows.hpp"
#include "libtorrent/aux_/win_file_handle.hpp"

#endif

namespace libtorrent {
namespace aux {

#ifdef TORRENT_LINUX
drive_info get_drive_info(std::string const& input)
{
	drive_info const def = drive_info::unknown;
	std::string path = input;
	struct stat st{};
	if (!stat_existing(path, st)) return def;

	// filesystem magic numbers from linux/magic.h. They are defined locally
	// since some are missing from older kernel headers.
	constexpr std::uint32_t fuse_super_magic = 0x65735546;
	constexpr std::uint32_t smb_super_magic = 0x517B;
	constexpr std::uint32_t cifs_magic_number = 0xFF534D42;
	constexpr std::uint32_t smb2_magic_number = 0xFE534D42;

	struct statfs stfs{};
	if (statfs(path.c_str(), &stfs) == 0)
	{
		// f_type is signed (__fsword_t) but the magic constants are
		// (sometimes unsigned) non-negative values. Compare against an
		// unsigned copy to avoid a sign-compare warning on 32-bit.
		auto const f_type = static_cast<std::make_unsigned_t<decltype(stfs.f_type)>>(stfs.f_type);

		// tmpfs and ramfs are backed by RAM, so memory mapping them is as
		// efficient as it gets. Treat them like DAX.
		if (f_type == TMPFS_MAGIC || f_type == RAMFS_MAGIC) return drive_info::ssd_dax;

		// most fuse-based filesystems are probably not remote
		// but sshfs is and fuse appears to not like memory mapped files very
		// much. So this is a conservative assumption.
		// SMB/CIFS and NFS are network filesystems that don't handle memory
		// mapped files well.
		if (f_type == fuse_super_magic || f_type == NFS_SUPER_MAGIC || f_type == smb_super_magic
			|| f_type == cifs_magic_number || f_type == smb2_magic_number)
			return drive_info::remote;
	}

	auto const device = whole_block_device("/sys/dev/block/" + device_number(st.st_dev));
	if (device.empty()) return def;
	auto const rotational = read_device_flag(device + "/queue/rotational");
	if (!rotational) return def;
	if (*rotational) return drive_info::spinning;
	return read_device_flag(device + "/queue/dax").value_or(false)
		? drive_info::ssd_dax : drive_info::ssd_disk;
}

#elif defined TORRENT_WINDOWS && !defined TORRENT_WINRT

drive_info get_drive_info(std::string const& path)
{
	drive_info const def = drive_info::unknown;

	auto const native_path = convert_to_native_path_string(complete(path));

	std::array<wchar_t, 300> volume_path;
	if (GetVolumePathNameW(native_path.c_str(), volume_path.data(), DWORD(volume_path.size())) == 0)
		return def;

	int const drive_type = GetDriveTypeW(volume_path.data());
	if (drive_type == DRIVE_REMOTE)
		return drive_info::remote;

	if (drive_type == DRIVE_RAMDISK)
		return drive_info::ssd_dax;

	DWORD fs_flags = 0;
	if (GetVolumeInformationW(volume_path.data()
		, nullptr, 0, nullptr, nullptr, &fs_flags, nullptr, 0))
	{
#ifndef FILE_DAX_VOLUME
#define FILE_DAX_VOLUME 0x20000000
#endif
		if (fs_flags & FILE_DAX_VOLUME)
			return drive_info::ssd_dax;
	}

	// these steps are documented here:
	// https://docs.microsoft.com/en-us/windows/win32/fileio/basic-and-dynamic-disks
	std::array<wchar_t, 300> volume_name;
	if (!GetVolumeNameForVolumeMountPointW(volume_path.data()
		, volume_name.data(), DWORD(volume_name.size())))
		return def;

	// strip trailing backslash
	auto const vol_name_len = ::wcslen(volume_name.data());
	if (vol_name_len > 0 && volume_name[vol_name_len-1] == L'\\')
		volume_name[vol_name_len - 1] = 0;

	aux::win_file_handle vol = CreateFileW(volume_name.data(), 0
		, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr
		, OPEN_EXISTING, {}, nullptr);
	if (vol.handle() == INVALID_HANDLE_VALUE)
		return def;

	struct extents_t
	{
		DWORD NumberOfDiskExtents;
		DISK_EXTENT Extents[4];
	};
	extents_t extents{};
	DWORD output_len = 0;
	if (!DeviceIoControl(vol.handle(), IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS
		, nullptr, 0, &extents, sizeof(extents), &output_len, nullptr))
		return def;

	std::optional<bool> seek_penalty;
	// a volume may span multiple physical disks, since we won't
	// know which physical disk we will access, make the
	// conservative assumption that we'll be on the worst one. If
	// one of the disks has seek-penalty, consider the whole volume
	// as a spinning disk and we should use a single hasher thread.
	for (int i = 0; i < int(extents.NumberOfDiskExtents); ++i)
	{
		std::array<wchar_t, 50> device_name{};
		::_snwprintf(device_name.data(), device_name.size()
			, L"\\\\?\\PhysicalDrive%d", extents.Extents[i].DiskNumber);

		aux::win_file_handle dev = CreateFileW(device_name.data(), 0
			, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr
			, OPEN_EXISTING, {}, nullptr);
		if (dev.handle() == INVALID_HANDLE_VALUE)
			continue;

#if _WIN32_WINNT >= 0x601
		STORAGE_PROPERTY_QUERY query{};
		query.PropertyId = StorageDeviceSeekPenaltyProperty;
		query.QueryType = PropertyExistsQuery;
		DEVICE_SEEK_PENALTY_DESCRIPTOR dev_seek{};

		output_len = 0;
		query.QueryType = PropertyStandardQuery;
		if (!DeviceIoControl(dev.handle(), IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &dev_seek, sizeof(dev_seek), &output_len, nullptr))
			continue;

		if (dev_seek.IncursSeekPenalty)
		{
			seek_penalty = true;
			break;
		}
		else if (!seek_penalty)
		{
			seek_penalty = false;
		}
#endif
	}
	if (seek_penalty) return *seek_penalty ? drive_info::spinning : drive_info::ssd_disk;
	return def;
}
#elif defined __APPLE__ && TARGET_OS_OSX

namespace {

bool stat_volume(std::string path, struct statfs& fs)
{
	path = complete(path);
	while (::statfs(path.c_str(), &fs) != 0)
	{
		if (!has_parent_path(path)) return false;
		path = parent_path(path);
	}
	return true;
}

io_service_t volume_service(std::string const& source)
{
	auto const offset = source.find("/dev/disk");
	if (offset == std::string::npos) return IO_OBJECT_NULL;
	return IOServiceGetMatchingService(MACH_PORT_NULL,
		IOBSDNameMatching(MACH_PORT_NULL, 0, source.c_str() + offset + 5));
}

// APFS introduces a synthesized whole disk between a volume and its
// physical stores. Use the outermost whole IOMedia object on each path.
void physical_media(io_registry_entry_t const node, std::vector<std::string>& disks)
{
	auto const before = disks.size();
	io_iterator_t parents = IO_OBJECT_NULL;
	if (IORegistryEntryGetParentIterator(node, kIOServicePlane, &parents) == KERN_SUCCESS)
	{
		auto iterator = scope_end([&] { IOObjectRelease(parents); });
		while (auto const parent = IOIteratorNext(parents))
		{
			auto release = scope_end([&] { IOObjectRelease(parent); });
			physical_media(parent, disks);
		}
	}
	if (before != disks.size() || !IOObjectConformsTo(node, kIOMediaClass)) return;

	auto const whole = IORegistryEntryCreateCFProperty(node, CFSTR(kIOMediaWholeKey), kCFAllocatorDefault, 0);
	if (!whole) return;
	bool const is_whole = CFEqual(whole, kCFBooleanTrue);
	CFRelease(whole);
	if (!is_whole) return;

	auto const bsd = IORegistryEntryCreateCFProperty(node, CFSTR(kIOBSDNameKey), kCFAllocatorDefault, 0);
	if (!bsd) return;
	auto release = scope_end([&] { CFRelease(bsd); });
	std::array<char, 64> name;
	if (CFGetTypeID(bsd) == CFStringGetTypeID()
		&& CFStringGetCString(static_cast<CFStringRef>(bsd), name.data(), name.size(), kCFStringEncodingUTF8))
		disks.push_back("device:" + std::string(name.data()));
}

} // anonymous namespace

drive_info get_drive_info(std::string const& path)
{
	struct statfs fs{};
	if (!stat_volume(path, fs)) return drive_info::unknown;
	if (!(fs.f_flags & MNT_LOCAL)) return drive_info::remote;
	auto const media = volume_service(fs.f_mntfromname);
	if (media == IO_OBJECT_NULL) return drive_info::unknown;
	auto release = scope_end([&] { IOObjectRelease(media); });
	auto const properties = IORegistryEntrySearchCFProperty(media, kIOServicePlane,
		CFSTR("Device Characteristics"), kCFAllocatorDefault,
		kIORegistryIterateParents | kIORegistryIterateRecursively);
	if (!properties) return drive_info::unknown;
	auto free_properties = scope_end([&] { CFRelease(properties); });
	if (CFGetTypeID(properties) != CFDictionaryGetTypeID()) return drive_info::unknown;
	auto const type = CFDictionaryGetValue(static_cast<CFDictionaryRef>(properties), CFSTR("Medium Type"));
	if (!type) return drive_info::unknown;
	if (CFEqual(type, CFSTR("Solid State"))) return drive_info::ssd_disk;
	return CFEqual(type, CFSTR("Rotational")) ? drive_info::spinning : drive_info::unknown;
}
#else

drive_info get_drive_info(std::string const&)
{
	return drive_info::unknown;
}
#endif


std::vector<std::string> const& get_drive_ids(std::string const& input, drive_id_cache& volume_cache)
{
	static std::vector<std::string> const unknown{std::string{}};
	[[maybe_unused]] auto const cached = [&](std::string const& volume, auto const& discover)
		-> std::vector<std::string> const& {
		auto const i = volume_cache.volumes.find(volume);
		if (i != volume_cache.volumes.end()) return i->second;
		std::vector<std::string> disks;
		discover(disks);
		if (disks.empty()) disks.push_back("volume:" + volume);
		std::sort(disks.begin(), disks.end());
		disks.erase(std::unique(disks.begin(), disks.end()), disks.end());
		return volume_cache.volumes.emplace(volume, std::move(disks)).first->second;
	};
#if defined TORRENT_LINUX
	std::string path = input;
	struct stat st{};
	if (!stat_existing(path, st)) return unknown;
	auto const number = device_number(st.st_dev);
	return cached(number, [&](auto& disks) {
		physical_disks(whole_block_device("/sys/dev/block/" + number), disks);
		if (disks.empty() && major(st.st_dev) == 0)
		{
			auto source = mount_source(path);
			if (!source.empty()) disks.push_back(std::move(source));
		}
	});
#elif defined TORRENT_WINDOWS && !defined TORRENT_WINRT
	std::string path = complete(input);
	std::array<wchar_t, 32768> mount;
	while (!GetVolumePathNameW(convert_to_native_path_string(path).c_str()
		, mount.data(), DWORD(mount.size())))
	{
		if (!has_parent_path(path)) return unknown;
		path = parent_path(path);
	}
	auto const root = convert_from_native_path(mount.data());
	auto const [mount_entry, inserted] = volume_cache.mount_paths.try_emplace(root, nullptr);
	if (!inserted) return *mount_entry->second;

	std::array<wchar_t, 300> name;
	if (!GetVolumeNameForVolumeMountPointW(mount.data(), name.data(), DWORD(name.size())))
	{
		mount_entry->second = &cached(root, [](auto&) {});
		return *mount_entry->second;
	}

	mount_entry->second = &cached(convert_from_native_path(name.data()), [&](auto& disks) {
		auto const len = std::wcslen(name.data());
		if (len == 0 || name[len - 1] != L'\\') return;
		name[len - 1] = 0;
		aux::win_file_handle handle = CreateFileW(name.data(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE
			, nullptr, OPEN_EXISTING, 0, nullptr);
		if (handle.handle() == INVALID_HANDLE_VALUE) return;

		struct
		{
			DWORD count;
			DISK_EXTENT extents[32];
		} extent_data{};
		DWORD returned = 0;
		if (!DeviceIoControl(handle.handle(), IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS
			, nullptr, 0, &extent_data, sizeof(extent_data), &returned, nullptr)
			|| extent_data.count == 0 || extent_data.count > 32)
			return;

		for (DWORD i = 0; i < extent_data.count; ++i)
			disks.push_back("device:" + std::to_string(extent_data.extents[i].DiskNumber));
	});
	return *mount_entry->second;
#elif defined __APPLE__ && TARGET_OS_OSX
	struct statfs fs{};
	if (!stat_volume(input, fs)) return unknown;
	std::string const source(fs.f_mntfromname);
	return cached(source, [&](auto& disks) {
		if (!(fs.f_flags & MNT_LOCAL)) return;
		auto const media = volume_service(source);
		if (media == IO_OBJECT_NULL) return;
		auto release = scope_end([&] { IOObjectRelease(media); });
		physical_media(media, disks);
	});
#else
	TORRENT_UNUSED(input);
	return unknown;
#endif
}
}
}

