// One HTTP GET for the NUS client: three tries, the whole body in memory, `cancel` checked while waiting.
// libcurl (http.cpp).
#pragma once
#include <atomic>
#include <string>
#include <vector>

namespace provision {

bool HttpGet(const std::string& url, std::vector<uint8_t>& out, std::string& error, const std::atomic<bool>* cancel);

}
