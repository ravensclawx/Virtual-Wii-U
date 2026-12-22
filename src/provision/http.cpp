// HTTP GET with libcurl. See http.h.
#include "provision/http.h"
#include <curl/curl.h>
#include <mutex>

namespace provision {

namespace {
size_t Collect(char* p, size_t size, size_t n, void* user) {
    auto* out = static_cast<std::vector<uint8_t>*>(user);
    out->insert(out->end(), reinterpret_cast<uint8_t*>(p), reinterpret_cast<uint8_t*>(p) + size * n);
    return size * n;
}
int Progress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* cancel = static_cast<const std::atomic<bool>*>(user);
    return cancel && cancel->load() ? 1 : 0;   // non-zero aborts the transfer
}
}

bool HttpGet(const std::string& url, std::vector<uint8_t>& out, std::string& error, const std::atomic<bool>* cancel) {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    for (int attempt = 0; attempt < 3; attempt++) {
        if (cancel && cancel->load()) { error = "Cancelled"; return false; }
        CURL* c = curl_easy_init();
        if (!c) { error = "libcurl could not start"; return false; }
        std::vector<uint8_t> body;
        char errbuf[CURL_ERROR_SIZE] = {};
        curl_easy_setopt(c, CURLOPT_URL, url.c_str());
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 30L);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 300L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, Collect);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, Progress);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(cancel));
        curl_easy_setopt(c, CURLOPT_ERRORBUFFER, errbuf);
        const CURLcode rc = curl_easy_perform(c);
        long status = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_cleanup(c);
        if (rc == CURLE_ABORTED_BY_CALLBACK) { error = "Cancelled"; return false; }
        if (rc == CURLE_OK && status == 200) { out = std::move(body); return true; }
        if (rc == CURLE_OK && status == 404) { error = "HTTP 404 for " + url; return false; }
        error = rc != CURLE_OK ? std::string(errbuf[0] ? errbuf : curl_easy_strerror(rc))
                               : "HTTP " + std::to_string(status) + " for " + url;
    }
    return false;
}

} // namespace provision
