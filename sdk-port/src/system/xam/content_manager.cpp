/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <array>
#include <cctype>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <queue>
#include <string>

#include <fmt/format.h>

#include <rex/filesystem.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/filesystem/devices/stfs_container_device.h>
#include <rex/cvar.h>
#include <rex/string.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xam/content_device.h>
#include <rex/system/xam/content_manager.h>
#include <rex/system/xfile.h>
#include <rex/system/xobject.h>

// Defined in kernel/xam/xam_content.cpp. Xenia ORs this into every opened
// package's licence (content_manager.cc:459) and LEGO Dimensions relies on
// that: the DLC .header files carry only bit 0, while the game tests higher
// bits before it will unlock a character wave.
REXCVAR_DECLARE(uint32_t, license_mask);

// The Xbox port cannot reach the content root from outside the app, so the
// downloadable content is read where the user keeps it (a USB drive). Either
// STFS packages as copied off a console or package folders already extracted
// (DLCnn.DAT2/.HDR2 inside), in a console content tree or loose.
REXCVAR_DEFINE_STRING(dlc_root, "", "Kernel",
                      "Folder with the downloadable content packages; empty uses the content root")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex {
namespace system {
namespace xam {

namespace {

bool IsDirectory(const std::filesystem::path& path) {
  rex::filesystem::FileInfo info;
  return rex::filesystem::GetInfo(path, &info) &&
         info.type == rex::filesystem::FileInfo::Type::kDirectory;
}

// An extracted package folder holds the DLC archives (DLCnn.DAT2/.HDR2);
// anything else in the chosen folder (the game, the update, system folders) is
// not a package.
bool IsExtractedDlcFolder(const std::filesystem::path& path) {
  for (const auto& info : rex::filesystem::ListFiles(path)) {
    if (info.type != rex::filesystem::FileInfo::Type::kFile) {
      continue;
    }
    auto extension = rex::path_to_utf8(info.name.extension());
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char ch) { return char(std::toupper(ch)); });
    if (extension == ".DAT2" || extension == ".HDR2") {
      return true;
    }
  }
  return false;
}

// The folder holding a title's marketplace packages under dlc_root, empty if
// dlc_root is not set. Accepts the console layout (with or without the
// Content folder), a title folder, a 00000002 folder, or - for the running
// title only - the packages loose in dlc_root.
std::filesystem::path ResolveDlcRoot(uint32_t title_id, bool running_title) {
  const std::string& root = REXCVAR_GET(dlc_root);
  if (root.empty()) {
    return {};
  }
  const auto base = rex::to_path(root);
  const auto title = rex::to_path(fmt::format("{:08X}", title_id));
  const std::filesystem::path candidates[] = {
      base / "0000000000000000" / title / "00000002",
      base / "Content" / "0000000000000000" / title / "00000002",
      base / title / "00000002",
      base / "00000002",
  };
  for (const auto& candidate : candidates) {
    if (IsDirectory(candidate)) {
      return candidate;
    }
  }
  // An alternate title must not pick up the running title's loose packages.
  return running_title ? base : candidates[0];
}

std::vector<XCONTENT_AGGREGATE_DATA> ListDlcPackages(const std::filesystem::path& root,
                                                     uint32_t device_id, uint32_t title_id) {
  std::vector<XCONTENT_AGGREGATE_DATA> result;
  static std::atomic<bool> logged{false};
  const bool log = !logged.exchange(true);
  for (const auto& file_info : rex::filesystem::ListFiles(root)) {
    const auto name = rex::path_to_utf8(file_info.name);
    std::u16string display_name = rex::path_to_utf16(file_info.name);
    const char* kind = "folder";
    if (name.size() > XCONTENT_AGGREGATE_DATA::file_name_capacity()) {
      if (log) {
        REXLOG_WARN("DLC: {} skipped, the name is longer than a content name can be", name);
      }
      continue;
    }
    if (file_info.type == rex::filesystem::FileInfo::Type::kDirectory) {
      if (!IsExtractedDlcFolder(root / file_info.name)) {
        continue;
      }
    } else {
      auto header = rex::filesystem::StfsContainerDevice::ReadPackageHeader(root / file_info.name);
      if (!header) {
        continue;  // Not an STFS package (readme, thumbnail...).
      }
      if (header->metadata.content_type != XContentType::kMarketplaceContent) {
        if (log) {
          REXLOG_INFO("DLC: {} is not downloadable content (type {:08X}), skipped", name,
                      uint32_t(header->metadata.content_type.get()));
        }
        continue;
      }
      const uint32_t package_title = header->metadata.execution_info.title_id;
      if (package_title && package_title != title_id) {
        if (log) {
          REXLOG_INFO("DLC: {} belongs to title {:08X}, skipped", name, package_title);
        }
        continue;
      }
      const auto stfs_name = header->metadata.display_name(rex::system::XLanguage::kEnglish);
      if (!stfs_name.empty()) {
        display_name = stfs_name;
      }
      kind = "STFS";
    }
    XCONTENT_AGGREGATE_DATA content_data;
    content_data.device_id = device_id;
    content_data.content_type = XContentType::kMarketplaceContent;
    content_data.set_display_name(display_name);
    content_data.set_file_name(name);
    content_data.title_id = title_id;
    content_data.xuid = 0;
    result.emplace_back(std::move(content_data));
    if (log) {
      REXLOG_INFO("DLC: {} ({}) \"{}\"", name, kind, rex::string::to_utf8(display_name));
    }
  }
  if (log) {
    REXLOG_INFO("DLC: {} package(s) in {}", result.size(), rex::path_to_utf8(root));
  }
  return result;
}

}  // namespace

static const char* kThumbnailFileName = "__thumbnail.png";

static const char* kGameUserContentDirName = "profile";

static const char* kGameContentHeaderDirName = "Headers";

static int content_device_id_ = 0;

static bool ContentPathExists(const std::filesystem::path& path) {
  // Keep metadata checks on the same FromApp path as content file handles.
  // std::filesystem may deny an externally selected UWP directory.
  rex::filesystem::FileInfo info;
  return rex::filesystem::GetInfo(path, &info);
}

ContentPackage::ContentPackage(KernelState* kernel_state, const std::string_view root_name,
                               const XCONTENT_AGGREGATE_DATA& data,
                               const std::filesystem::path& package_path)
    : kernel_state_(kernel_state), root_name_(root_name), package_path_(package_path), license_(0) {
  device_path_ = fmt::format("\\Device\\Content\\{0}\\", ++content_device_id_);
  content_data_ = data;
}

bool ContentPackage::Initialize() {
  auto fs = kernel_state_->file_system();
  std::unique_ptr<rex::filesystem::Device> device;
  // A package file is a console STFS package, read in place; a folder is a
  // package that is already extracted (or a save).
  if (!IsDirectory(package_path_) &&
      content_data_.content_type == XContentType::kMarketplaceContent) {
    device = std::make_unique<rex::filesystem::StfsContainerDevice>(device_path_, package_path_);
  } else {
    device = std::make_unique<rex::filesystem::HostPathDevice>(device_path_, package_path_, false,
                                                               /*allow_share_delete=*/true);
  }
  if (!device->Initialize()) {
    REXLOG_ERROR("Unable to mount content: {}", rex::path_to_utf8(package_path_));
    return false;
  }
  if (!fs->RegisterDevice(std::move(device))) return false;
  if (!fs->RegisterSymbolicLink(root_name_ + ":", device_path_)) {
    fs->UnregisterDevice(device_path_);
    return false;
  }
  mounted_ = true;
  return true;
}

ContentPackage::~ContentPackage() {
  if (!mounted_) return;
  auto fs = kernel_state_->file_system();
  fs->UnregisterSymbolicLink(root_name_ + ":");
  fs->UnregisterDevice(device_path_);
}

void ContentPackage::LoadPackageLicenseMask(const std::filesystem::path header_path) {
  rex::filesystem::FileInfo header_info;
  if (!rex::filesystem::GetInfo(header_path, &header_info)) {
    return;
  }

  auto file = rex::filesystem::OpenFile(header_path, "rb");
  if (!file) {
    return;
  }

  auto file_size = header_info.total_size;
  if (file_size < sizeof(XCONTENT_AGGREGATE_DATA) + sizeof(license_)) {
    fclose(file);
    return;
  }

  fseek(file, sizeof(XCONTENT_AGGREGATE_DATA), SEEK_SET);
  fread(&license_, 1, sizeof(license_), file);
  fclose(file);
}

ContentManager::ContentManager(KernelState* kernel_state, const std::filesystem::path& root_path)
    : kernel_state_(kernel_state), root_path_(root_path) {}

ContentManager::~ContentManager() = default;

std::filesystem::path ContentManager::ResolvePackageRoot(uint64_t xuid, XContentType content_type,
                                                         uint32_t title_id) {
  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }
  auto xuid_str = fmt::format("{:016X}", xuid);
  if (content_type == XContentType::kMarketplaceContent) {
    if (auto dlc_root = ResolveDlcRoot(title_id, title_id == kernel_state_->title_id());
        !dlc_root.empty()) {
      return dlc_root;
    }
  }
  auto title_id_str = fmt::format("{:08X}", title_id);
  auto content_type_str = fmt::format("{:08X}", uint32_t(content_type));

  // Package root path:
  // content_root/xuid/title_id/content_type/
  return root_path_ / xuid_str / title_id_str / content_type_str;
}

std::filesystem::path ContentManager::ResolvePackagePath(uint64_t xuid,
                                                         const XCONTENT_AGGREGATE_DATA& data) {
  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;

  // DLCs are stored in common directory
  if (data.content_type == XContentType::kMarketplaceContent) {
    used_xuid = 0;
  }

  // Content path:
  // content_root/xuid/title_id/content_type/data_file_name/
  auto package_root = ResolvePackageRoot(used_xuid, data.content_type, data.title_id);
  return package_root / rex::to_path(data.file_name());
}

std::filesystem::path ContentManager::ResolvePackageHeaderPath(const std::string_view file_name,
                                                               uint64_t xuid, uint32_t title_id,
                                                               XContentType content_type) const {
  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }

  if (content_type == XContentType::kMarketplaceContent) {
    xuid = 0;
  }

  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id_str = fmt::format("{:08X}", title_id);
  auto content_type_str = fmt::format("{:08X}", uint32_t(content_type));
  std::string final_name = std::string(file_name) + ".header";

  // Header root path:
  // content_root/xuid/title_id/Headers/content_type/filename.header
  return root_path_ / xuid_str / title_id_str / kGameContentHeaderDirName / content_type_str /
         final_name;
}

std::vector<XCONTENT_AGGREGATE_DATA> ContentManager::ListContent(uint32_t device_id, uint64_t xuid,
                                                                 XContentType content_type,
                                                                 uint32_t title_id) {
  std::vector<XCONTENT_AGGREGATE_DATA> result;

  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }

  if (content_type == XContentType::kMarketplaceContent && !REXCVAR_GET(dlc_root).empty()) {
    // Downloadable content is common to all profiles; the enumerators ask
    // again with xuid 0, so list it there only.
    if (xuid != 0) {
      return result;
    }
    return ListDlcPackages(ResolvePackageRoot(0, content_type, title_id), device_id, title_id);
  }

  // Search path:
  // content_root/xuid/title_id/type_name/*
  auto package_root = ResolvePackageRoot(xuid, content_type, title_id);
  auto file_infos = rex::filesystem::ListFiles(package_root);
  for (const auto& file_info : file_infos) {
    if (file_info.type != rex::filesystem::FileInfo::Type::kDirectory) {
      // Directories only.
      continue;
    }

    XCONTENT_AGGREGATE_DATA content_data;
    if (ReadContentHeaderFile(rex::path_to_utf8(file_info.name), xuid, title_id, content_type,
                              content_data) == X_ERROR_SUCCESS) {
      result.emplace_back(std::move(content_data));
    } else {
      content_data.device_id = device_id;
      content_data.content_type = content_type;
      content_data.set_display_name(rex::path_to_utf16(file_info.name));
      content_data.set_file_name(rex::path_to_utf8(file_info.name));
      content_data.title_id = title_id;
      content_data.xuid = xuid;
      result.emplace_back(std::move(content_data));
    }
  }

  return result;
}

std::unique_ptr<ContentPackage> ContentManager::ResolvePackage(
    const std::string_view root_name, uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  auto package_path = ResolvePackagePath(xuid, data);
  if (!ContentPathExists(package_path)) {
    return nullptr;
  }
  auto package = std::make_unique<ContentPackage>(kernel_state_, root_name, data, package_path);
  if (!package->Initialize()) return nullptr;
  return package;
}

bool ContentManager::ContentExists(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  auto path = ResolvePackagePath(xuid, data);
  return ContentPathExists(path);
}

X_RESULT ContentManager::WriteContentHeaderFile(uint64_t xuid, XCONTENT_AGGREGATE_DATA data,
                                                uint32_t license_mask) {
  if (data.title_id == uint32_t(-1)) {
    data.title_id = kernel_state_->title_id();
  }
  if (data.xuid == uint64_t(-1)) {
    data.xuid = xuid;
  }
  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;

  auto header_path =
      ResolvePackageHeaderPath(data.file_name(), used_xuid, data.title_id, data.content_type);
  auto parent_path = header_path.parent_path();

  if (!rex::filesystem::CreateFolder(parent_path)) return X_ERROR_ACCESS_DENIED;

  auto file = rex::filesystem::OpenFile(header_path, "wb");
  if (!file) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  bool written = fwrite(&data, 1, sizeof(XCONTENT_AGGREGATE_DATA), file) ==
                 sizeof(XCONTENT_AGGREGATE_DATA);
  if (license_mask != 0) {
    written = (fwrite(&license_mask, 1, sizeof(license_mask), file) == sizeof(license_mask)) && written;
  }
  const bool closed = fclose(file) == 0;
  if (!written || !closed) {
    REXLOG_ERROR("Failed writing content header: {}", rex::path_to_utf8(header_path));
    return X_ERROR_ACCESS_DENIED;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::ReadContentHeaderFile(const std::string_view file_name, uint64_t xuid,
                                               uint32_t title_id, XContentType content_type,
                                               XCONTENT_AGGREGATE_DATA& data) const {
  auto header_file_path = ResolvePackageHeaderPath(file_name, xuid, title_id, content_type);
  constexpr uint32_t header_size = sizeof(XCONTENT_AGGREGATE_DATA);

  rex::filesystem::FileInfo header_info;
  if (!rex::filesystem::GetInfo(header_file_path, &header_info)) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  auto file = rex::filesystem::OpenFile(header_file_path, "rb");
  if (!file) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  auto file_size = header_info.total_size;
  if (file_size < header_size) {
    fclose(file);
    return X_ERROR_FILE_NOT_FOUND;
  }

  std::array<uint8_t, header_size> buffer;
  size_t result = fread(buffer.data(), 1, header_size, file);
  fclose(file);

  if (result != header_size) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  std::memcpy(&data, buffer.data(), buffer.size());
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::CreateContent(const std::string_view root_name, uint64_t xuid,
                                       const XCONTENT_AGGREGATE_DATA& data) {
  {
    auto global_lock = global_critical_region_.Acquire();
    if (open_packages_.count(string::string_key_case(root_name))) {
      return X_ERROR_ALREADY_EXISTS;
    }
  }

  auto package_path = ResolvePackagePath(xuid, data);
  if (ContentPathExists(package_path)) {
    return X_ERROR_ALREADY_EXISTS;
  }
  if (!rex::filesystem::CreateFolder(package_path)) {
    return X_ERROR_ACCESS_DENIED;
  }
  auto package = ResolvePackage(root_name, xuid, data);
  if (!package) return X_ERROR_ACCESS_DENIED;

  {
    auto global_lock = global_critical_region_.Acquire();
    if (open_packages_.count(string::string_key_case(root_name))) {
      return X_ERROR_ALREADY_EXISTS;
    }
    open_packages_.insert({string::string_key_case::create(root_name), package.release()});
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::OpenContent(const std::string_view root_name, uint64_t xuid,
                                     const XCONTENT_AGGREGATE_DATA& data,
                                     uint32_t& content_license) {
  {
    auto global_lock = global_critical_region_.Acquire();
    if (open_packages_.count(string::string_key_case(root_name))) {
      return X_ERROR_ALREADY_EXISTS;
    }
  }

  auto package_path = ResolvePackagePath(xuid, data);
  if (!ContentPathExists(package_path)) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  auto package = ResolvePackage(root_name, xuid, data);
  if (!package) return X_ERROR_ACCESS_DENIED;
  package->LoadPackageLicenseMask(ResolvePackageHeaderPath(
      data.file_name(), xuid, kernel_state_->title_id(), data.content_type));
  content_license = package->GetPackageLicense();
  if (REXCVAR_GET(license_mask) > 1) {
    content_license |= REXCVAR_GET(license_mask);
  }

  {
    auto global_lock = global_critical_region_.Acquire();
    if (open_packages_.count(string::string_key_case(root_name))) {
      return X_ERROR_ALREADY_EXISTS;
    }
    open_packages_.insert({string::string_key_case::create(root_name), package.release()});
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::CloseContent(const std::string_view root_name) {
  ContentPackage* package = nullptr;
  {
    auto global_lock = global_critical_region_.Acquire();
    // Some games use different casing between Create and Close (e.g. "save" vs "SAVE")
    auto it = open_packages_.find(string::string_key_case(root_name));
    if (it == open_packages_.end()) {
      return X_ERROR_FILE_NOT_FOUND;
    }
    package = DetachPackage(it);
  }
  delete package;
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::GetContentThumbnail(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
                                             std::vector<uint8_t>* buffer) {
  auto global_lock = global_critical_region_.Acquire();
  auto package_path = ResolvePackagePath(xuid, data);
  auto thumb_path = package_path / kThumbnailFileName;
  if (ContentPathExists(thumb_path)) {
    auto file = rex::filesystem::OpenFile(thumb_path, "rb");
    if (!file) return X_ERROR_ACCESS_DENIED;
    if (!rex::filesystem::Seek(file, 0, SEEK_END)) {
      fclose(file);
      return X_ERROR_ACCESS_DENIED;
    }
    const auto file_len = rex::filesystem::Tell(file);
    if (file_len < 0 || !rex::filesystem::Seek(file, 0, SEEK_SET)) {
      fclose(file);
      return X_ERROR_ACCESS_DENIED;
    }
    buffer->resize(static_cast<size_t>(file_len));
    const auto read = fread(buffer->data(), 1, buffer->size(), file);
    fclose(file);
    if (read != buffer->size()) return X_ERROR_ACCESS_DENIED;
    return X_ERROR_SUCCESS;
  } else {
    return X_ERROR_FILE_NOT_FOUND;
  }
}

X_RESULT ContentManager::SetContentThumbnail(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
                                             std::vector<uint8_t> buffer) {
  auto global_lock = global_critical_region_.Acquire();
  auto package_path = ResolvePackagePath(xuid, data);
  if (rex::filesystem::CreateFolder(package_path)) {
    auto thumb_path = package_path / kThumbnailFileName;
    auto file = rex::filesystem::OpenFile(thumb_path, "wb");
    if (!file) return X_ERROR_ACCESS_DENIED;
    const bool written = fwrite(buffer.data(), 1, buffer.size(), file) == buffer.size();
    const bool closed = fclose(file) == 0;
    if (!written || !closed) return X_ERROR_ACCESS_DENIED;
    return X_ERROR_SUCCESS;
  } else {
    return X_ERROR_FILE_NOT_FOUND;
  }
}

X_RESULT ContentManager::DeleteContent(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  auto global_lock = global_critical_region_.Acquire();
  if (data.content_type == XContentType::kMarketplaceContent && !REXCVAR_GET(dlc_root).empty()) {
    REXLOG_WARN("DLC: refused to delete {} from the user's DLC folder", data.file_name());
    return X_ERROR_ACCESS_DENIED;
  }

  if (IsContentOpen(data)) {
    // TODO(Gliniak): Get real error code for this case.
    return X_ERROR_ACCESS_DENIED;
  }

  auto package_path = ResolvePackagePath(xuid, data);
  std::error_code ec;
  auto dir_removed = std::filesystem::remove_all(package_path, ec);
  if (ec) {
    return X_ERROR_ACCESS_DENIED;
  }

  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;
  auto header_path =
      ResolvePackageHeaderPath(data.file_name(), used_xuid, data.title_id, data.content_type);
  std::error_code ec2;
  bool header_removed = std::filesystem::remove(header_path, ec2);
  if (ec2) {
    return X_ERROR_ACCESS_DENIED;
  }

  if (dir_removed > 0 || header_removed) {
    return X_ERROR_SUCCESS;
  }
  return X_ERROR_FILE_NOT_FOUND;
}

X_RESULT ContentManager::UnmountContent(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  ContentPackage* package = nullptr;
  {
    auto global_lock = global_critical_region_.Acquire();
    auto it = FindOpenPackageByData(data);
    if (it == open_packages_.end()) {
      return X_ERROR_FILE_NOT_FOUND;
    }
    package = DetachPackage(it);
  }
  delete package;
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::UnmountAndDeleteContent(uint64_t xuid,
                                                 const XCONTENT_AGGREGATE_DATA& data) {
  // Unmount phase: tolerant of not-mounted state
  ContentPackage* package = nullptr;
  {
    auto global_lock = global_critical_region_.Acquire();
    auto it = FindOpenPackageByData(data);
    if (it != open_packages_.end()) {
      package = DetachPackage(it);
    }
  }
  delete package;
  if (data.content_type == XContentType::kMarketplaceContent && !REXCVAR_GET(dlc_root).empty()) {
    REXLOG_WARN("DLC: refused to delete {} from the user's DLC folder", data.file_name());
    return X_ERROR_ACCESS_DENIED;
  }

  // Delete phase: remove package directory and .header file
  auto package_path = ResolvePackagePath(xuid, data);

  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;
  auto header_path =
      ResolvePackageHeaderPath(data.file_name(), used_xuid, data.title_id, data.content_type);

  std::error_code ec;
  auto dir_removed = std::filesystem::remove_all(package_path, ec);
  if (ec) {
    return X_ERROR_ACCESS_DENIED;
  }

  std::error_code ec2;
  bool header_removed = std::filesystem::remove(header_path, ec2);
  if (ec2) {
    return X_ERROR_ACCESS_DENIED;
  }

  if (dir_removed > 0 || header_removed) {
    return X_ERROR_SUCCESS;
  }
  return X_ERROR_FILE_NOT_FOUND;
}

std::filesystem::path ContentManager::ResolveGameUserContentPath() {
  auto title_id = fmt::format("{:08X}", kernel_state_->title_id());
  auto user_name = rex::to_path(kernel_state_->user_profile()->name());

  // Per-game per-profile data location:
  // content_root/title_id/profile/user_name
  return root_path_ / title_id / kGameUserContentDirName / user_name;
}

std::unordered_map<string::string_key_case, ContentPackage*,
                   string::string_key_case::Hash>::iterator
ContentManager::FindOpenPackageByData(const XCONTENT_AGGREGATE_DATA& data) {
  // Resolve kCurrentlyRunningTitleId so both sides compare actual title IDs.
  uint32_t query_title = data.title_id;
  if (query_title == kCurrentlyRunningTitleId) {
    query_title = kernel_state_->title_id();
  }

  for (auto it = open_packages_.begin(); it != open_packages_.end(); ++it) {
    const auto& pkg = it->second->GetPackageContentData();

    uint32_t pkg_title = pkg.title_id;
    if (pkg_title == kCurrentlyRunningTitleId) {
      pkg_title = kernel_state_->title_id();
    }

    // Match on content_type + file_name + resolved title_id.
    // device_id is a virtual storage selector, not a content identifier.
    if (data.content_type == pkg.content_type && data.file_name() == pkg.file_name() &&
        query_title == pkg_title) {
      return it;
    }
  }
  return open_packages_.end();
}

ContentPackage* ContentManager::DetachPackage(
    std::unordered_map<string::string_key_case, ContentPackage*,
                       string::string_key_case::Hash>::iterator it) {
  CloseOpenedFilesFromContent(it->first.view());
  ContentPackage* package = it->second;
  open_packages_.erase(it);
  return package;
}

bool ContentManager::IsContentOpen(const XCONTENT_AGGREGATE_DATA& data) const {
  return std::any_of(open_packages_.cbegin(), open_packages_.cend(), [&data](const auto& content) {
    return data == content.second->GetPackageContentData();
  });
}

std::filesystem::path ContentManager::GetOpenPackagePath(const std::string_view root_name) const {
  auto it = open_packages_.find(string::string_key_case(root_name));
  if (it == open_packages_.end()) {
    return {};
  }
  return it->second->package_path();
}

void ContentManager::CloseOpenedFilesFromContent(const std::string_view root_name) {
  // TODO(Gliniak): Cleanup this code to care only about handles
  // related to provided content
  const std::vector<object_ref<XFile>> all_files_handles =
      kernel_state_->object_table()->GetObjectsByType<XFile>(XObject::Type::File);

  std::string resolved_path = "";
  kernel_state_->file_system()->FindSymbolicLink(std::string(root_name) + ':', resolved_path);

  for (const object_ref<XFile>& file : all_files_handles) {
    std::string file_path = file->entry()->absolute_path();
    bool is_file_inside_content = rex::string::utf8_starts_with(file_path, resolved_path);

    if (is_file_inside_content) {
      file->ReleaseHandle();
    }
  }
}

static X_RESULT ExtractEntry(rex::filesystem::Entry* entry,
                             const std::filesystem::path& base_path) {
  auto dest_path = base_path / rex::to_path(rex::string::utf8_fix_path_separators(entry->path()));

  if (entry->attributes() & rex::filesystem::kFileAttributeDirectory) {
    if (!rex::filesystem::CreateFolder(dest_path)) {
      return X_ERROR_ACCESS_DENIED;
    }
    return X_ERROR_SUCCESS;
  }

  // Ensure parent directory exists
  if (!rex::filesystem::CreateParentFolder(dest_path)) return X_ERROR_ACCESS_DENIED;

  rex::filesystem::File* in_file = nullptr;
  X_STATUS status = entry->Open(rex::filesystem::FileAccess::kFileReadData, &in_file);
  if (status != X_STATUS_SUCCESS) {
    return X_ERROR_ACCESS_DENIED;
  }

  auto out_file = rex::filesystem::OpenFile(dest_path, "wb");
  if (!out_file) {
    in_file->Destroy();
    return X_ERROR_ACCESS_DENIED;
  }

  constexpr size_t kBufferSize = 4 * 1024 * 1024;  // 4 MiB
  auto buffer = std::make_unique<uint8_t[]>(kBufferSize);
  size_t remaining = entry->size();
  size_t offset = 0;

  while (remaining > 0) {
    size_t bytes_read = 0;
    size_t to_read = std::min(remaining, kBufferSize);
    const auto read_status = in_file->ReadSync(std::span<uint8_t>(buffer.get(), to_read), offset, &bytes_read);
    if (XFAILED(read_status) || bytes_read == 0) {
      break;
    }
    if (fwrite(buffer.get(), 1, bytes_read, out_file) != bytes_read) break;
    offset += bytes_read;
    remaining -= bytes_read;
  }

  const bool closed = fclose(out_file) == 0;
  in_file->Destroy();
  return remaining == 0 && closed ? X_ERROR_SUCCESS : X_ERROR_ACCESS_DENIED;
}

X_RESULT ContentManager::InstallContent(const std::filesystem::path& package_path) {
  if (!ContentPathExists(package_path)) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  // Mount the STFS package as a virtual filesystem device
  auto device = std::make_unique<rex::filesystem::StfsContainerDevice>("", package_path);
  if (!device->Initialize()) {
    return X_ERROR_ACCESS_DENIED;
  }

  // Derive install destination:
  // root_path_/0000000000000000/{title_id}/00000002/{filename}/
  auto file_name = rex::path_to_utf8(package_path.filename());

  XCONTENT_AGGREGATE_DATA content_data;
  content_data.device_id = static_cast<uint32_t>(DummyDeviceId::HDD);
  content_data.content_type = XContentType::kMarketplaceContent;
  content_data.title_id = kernel_state_->title_id();
  content_data.xuid = 0;
  content_data.set_file_name(file_name);

  // Read display name from STFS metadata
  auto display_name = device->header().metadata.display_name(rex::system::XLanguage::kEnglish);
  if (!display_name.empty()) {
    content_data.set_display_name(display_name);
  } else {
    content_data.set_display_name(rex::path_to_utf16(package_path.filename()));
  }

  auto install_path = ResolvePackagePath(0, content_data);

  // Create destination directory
  if (!rex::filesystem::CreateFolder(install_path)) {
    return X_ERROR_ACCESS_DENIED;
  }

  // Extract all files breadth-first
  auto* root = device->ResolvePath("");
  if (!root) {
    return X_ERROR_ACCESS_DENIED;
  }

  std::queue<rex::filesystem::Entry*> queue;
  queue.push(root);

  while (!queue.empty()) {
    auto* entry = queue.front();
    queue.pop();

    for (auto& child : entry->children()) {
      queue.push(child.get());
    }

    auto result = ExtractEntry(entry, install_path);
    if (result != X_ERROR_SUCCESS) {
      return result;
    }
  }

  // Compute license mask from STFS header licenses
  uint32_t license_mask = 0;
  for (size_t i = 0; i < 0x10; i++) {
    if (device->header().header.licenses[i].license_flags) {
      license_mask |= device->header().header.licenses[i].license_bits;
    }
  }

  // Write .header file
  return WriteContentHeaderFile(0, content_data, license_mask);
}

}  // namespace xam
}  // namespace system
}  // namespace rex
