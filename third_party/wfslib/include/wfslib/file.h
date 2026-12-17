/*
 * Copyright (C) 2017 koolkdev
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include "entry.h"

class QuotaArea;
class FileResizer;

class File : public Entry, public std::enable_shared_from_this<File> {
  class LayoutAccessor;
  class InlineLayoutAccessor;
  class BlockListLayoutAccessor;
  class BlocksLayoutAccessor;
  class LargeBlocksLayoutAccessor;
  class ClustersLayoutAccessor;
  class ClusterMetadataBlocksLayoutAccessor;

 public:
  File(EntryHandlePtr handle, std::shared_ptr<QuotaArea> quota) : Entry(std::move(handle)), quota_(std::move(quota)) {}

  uint32_t Size() const;
  uint32_t SizeOnDisk() const;
  void Resize(size_t new_size);

  bool IsEncrypted() const;

  size_t Read(size_t offset, void* dst, size_t n);
  size_t Write(size_t offset, const void* src, size_t n);

 private:
  friend class FileResizer;

  std::shared_ptr<QuotaArea> quota() const { return quota_; }

  std::shared_ptr<QuotaArea> quota_;

  static std::unique_ptr<LayoutAccessor> CreateLayoutAccessor(std::shared_ptr<File> file);
};
