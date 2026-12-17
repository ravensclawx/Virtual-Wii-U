/*
 * Copyright (C) 2017 koolkdev
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#include <cctype>
#include <stdexcept>

#include "structs.h"

std::string EntryMetadata::GetCaseSensitiveName(std::string_view name) const {
  if (filename_length.value() != name.size()) {
    throw std::runtime_error("Unexpected filename length");
  }
  const uint8_t* bits = reinterpret_cast<const uint8_t*>(&case_bitmap);
  std::string final_name;
  final_name.reserve(name.size());
  for (size_t i = 0; i < name.size(); i++) {
    const bool upper = ((bits[i / 8] >> (i % 8)) & 1u) != 0;
    const unsigned char c = static_cast<unsigned char>(name[i]);
    final_name.push_back(static_cast<char>(upper ? std::toupper(c) : std::tolower(c)));
  }
  return final_name;
}
