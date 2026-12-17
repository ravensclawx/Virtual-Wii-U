/*
 * Copyright (C) 2017 koolkdev
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#include "directory.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <utility>
#include <vector>

#include "file.h"
#include "quota_area.h"

namespace {

std::vector<std::byte> BuildEntryMetadata(std::string_view name, uint32_t flags, uint32_t dir_block,
                                          uint32_t owner, uint32_t group, uint32_t mode) {
  const size_t base_sz = offsetof(EntryMetadata, case_bitmap) + div_ceil(name.size(), 8);
  const size_t alloc_sz = std::bit_ceil(std::max<size_t>(64, base_sz));
  const uint8_t log2_sz = static_cast<uint8_t>(std::countr_zero(alloc_sz));
  std::vector<std::byte> buf(alloc_sz, std::byte{0});
  auto* m = reinterpret_cast<EntryMetadata*>(buf.data());
  m->flags = flags;
  m->size_on_disk = 0;
  m->ctime = 0;
  m->mtime = 0;
  m->unknown = 0;
  m->file_size = 0;
  m->directory_block_number = dir_block;
  m->permissions.owner = owner;
  m->permissions.group = group;
  m->permissions.mode = mode;
  m->metadata_log2_size = log2_sz;
  m->size_category = 0;
  m->filename_length = static_cast<uint8_t>(name.size());
  uint8_t* bits = reinterpret_cast<uint8_t*>(&m->case_bitmap);
  for (size_t i = 0; i < name.size(); i++) {
    if (std::isupper(static_cast<unsigned char>(name[i]))) {
      bits[i / 8] |= static_cast<uint8_t>(1u << (i % 8));
    }
  }
  return buf;
}

std::string Lowercase(std::string_view name) {
  std::string s(name);
  std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

}  // namespace

Directory::Directory(EntryHandlePtr handle, std::shared_ptr<QuotaArea> quota, std::shared_ptr<DirectoryMap> map)
    : Entry(std::move(handle)), quota_(std::move(quota)), map_(std::move(map)) {}

std::expected<std::shared_ptr<Directory>, WfsError> Directory::CreateDirectory(
    std::string_view name, uint32_t owner, uint32_t group, uint32_t mode) {
  if (auto existing = GetDirectory(name); existing.has_value()) return existing;
  auto block = quota_->AllocMetadataBlock();
  if (!block.has_value()) return std::unexpected(block.error());
  DirectoryMap sub_map(quota_, *block);
  sub_map.Init();
  const uint32_t area_blk = quota_->to_area_block_number((*block)->physical_block_number());
  auto buf = BuildEntryMetadata(name, EntryMetadata::DIRECTORY | EntryMetadata::AREA_SIZE_REGULAR, area_blk, owner,
                                group, mode);
  auto* m = reinterpret_cast<EntryMetadata*>(buf.data());
  m->size_on_disk = 0x14;
  m->quota_blocks_count = quota_->blocks_count();
  const std::string key = Lowercase(name);
  if (!map_->insert(key, reinterpret_cast<const EntryMetadata*>(buf.data()))) {
    return std::unexpected(WfsError::kNoSpace);
  }
  return GetDirectory(name);
}

std::expected<std::shared_ptr<File>, WfsError> Directory::CreateFile(
    std::string_view name, uint32_t owner, uint32_t group, uint32_t mode, uint32_t flags) {
  auto buf = BuildEntryMetadata(name, flags, 0, owner, group, mode);
  const std::string key = Lowercase(name);
  if (!map_->insert(key, reinterpret_cast<const EntryMetadata*>(buf.data()))) {
    return std::unexpected(WfsError::kNoSpace);
  }
  return GetFile(name);
}

std::expected<std::shared_ptr<Entry>, WfsError> Directory::GetEntry(std::string_view name) const {
  try {
    auto it = find(name);
    if (it.is_end()) {
      return std::unexpected(WfsError::kEntryNotFound);
    }
    return (*it).entry;
  } catch (const WfsException& e) {
    return std::unexpected(e.error());
  }
}

std::expected<std::shared_ptr<Directory>, WfsError> Directory::GetDirectory(std::string_view name) const {
  auto entry = GetEntry(name);
  if (!entry.has_value())
    return std::unexpected(entry.error());
  if (!(*entry)->is_directory()) {
    // Not a directory
    return std::unexpected(kNotDirectory);
  }
  return std::dynamic_pointer_cast<Directory>(*entry);
}

std::expected<std::shared_ptr<File>, WfsError> Directory::GetFile(std::string_view name) const {
  auto entry = GetEntry(name);
  if (!entry.has_value())
    return std::unexpected(entry.error());
  if (!(*entry)->is_file()) {
    // Not a file
    return std::unexpected(kNotFile);
  }
  return std::dynamic_pointer_cast<File>(*entry);
}

Directory::iterator Directory::find(std::string_view key) const {
  std::string lowercase_key{key};
  // to lowercase
  std::ranges::transform(lowercase_key, lowercase_key.begin(), [](char c) { return std::tolower(c); });
  return {map_, map_->find(lowercase_key)};
}
