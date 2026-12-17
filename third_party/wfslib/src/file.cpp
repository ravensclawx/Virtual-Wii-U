/*
 * Copyright (C) 2017 koolkdev
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#include "file.h"

#include <algorithm>

#include "block.h"
#include "file_layout_accessor.h"
#include "file_resizer.h"

uint32_t File::Size() const {
  return metadata()->file_size.value();
}

uint32_t File::SizeOnDisk() const {
  return metadata()->size_on_disk.value();
}

bool File::IsEncrypted() const {
  return !(metadata()->flags.value() & EntryMetadata::UNENCRYPTED_FILE);
}

void File::Resize(size_t new_size) {
  FileResizer(shared_from_this()).Resize(new_size);
}

size_t File::Read(size_t offset, void* dst, size_t n) {
  const size_t file_size = Size();
  if (offset >= file_size || n == 0)
    return 0;
  const size_t result = std::min(n, file_size - offset);
  auto layout = CreateLayoutAccessor(shared_from_this());
  auto* out = reinterpret_cast<std::byte*>(dst);
  size_t to_read = result;
  while (to_read > 0) {
    size_t got = layout->Read(out, offset, to_read);
    if (got == 0)
      break;
    out += got;
    offset += got;
    to_read -= got;
  }
  return result - to_read;
}

size_t File::Write(size_t offset, const void* src, size_t n) {
  if (n == 0)
    return 0;
  const size_t write_end = offset + n;
  if (write_end > Size())
    Resize(write_end);
  const size_t resized = Size();
  if (offset >= resized)
    return 0;
  const size_t result = std::min(n, resized - offset);
  auto layout = CreateLayoutAccessor(shared_from_this());
  const auto* in = reinterpret_cast<const std::byte*>(src);
  size_t to_write = result;
  while (to_write > 0) {
    size_t wrote = layout->Write(in, offset, to_write);
    if (wrote == 0)
      break;
    in += wrote;
    offset += wrote;
    to_write -= wrote;
  }
  return result - to_write;
}
