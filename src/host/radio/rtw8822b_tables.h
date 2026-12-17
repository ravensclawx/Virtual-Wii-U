// SPDX-License-Identifier: BSD-3-Clause
// Realtek RTL8822B hardware initialization tables (from Realtek BSD-3-Clause rtw88).
#pragma once
#include <cstddef>
#include <cstdint>

namespace host::radio::rtw8822b_tables {

extern const uint32_t kMacTable[];
extern const size_t kMacTableSize;
extern const uint32_t kAgcTable[];
extern const size_t kAgcTableSize;
extern const uint32_t kBbTable[];
extern const size_t kBbTableSize;
extern const uint32_t kRfATable[];
extern const size_t kRfATableSize;
extern const uint32_t kRfBTable[];
extern const size_t kRfBTableSize;

} // namespace host::radio::rtw8822b_tables
