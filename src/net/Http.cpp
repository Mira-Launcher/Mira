#include "net/Http.h"

#include <curl/curl.h>
#include <dlfcn.h>
#ifdef __GLIBC__
#endif
#include <strings.h>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <format>
#include <map>
#include <mutex>
#include <thread>

#include "core/Log.h"
#include "core/Memory.h"
#include "net/HttpCache.h"

namespace mira::net {

namespace {

constexpr auto kIdle = std::chrono::seconds(60);  // the pool closes after this long unused

struct Transfer {
  const Request* request = nullptr;
  CURL* easy = nullptr;
  curl_slist* headers = nullptr;
  curl_mime* mime = nullptr;
  std::FILE* file = nullptr;
  curl_off_t resume_from = 0;
  bool decided = false;  // whether the body goes to the file, decided on its first bytes
  bool to_body = true;
  std::uintmax_t written = 0;
  std::string failure;  // set by a callback: "too_large", "disk_full"
  CURLcode result = CURLE_OK;
  bool done = false;
  Response response;
  char error[CURL_ERROR_SIZE] = {};
};

size_t OnHeader(char* data, size_t size, size_t count, void* user) {
  auto& transfer = *static_cast<Transfer*>(user);
  const std::string_view line(data, size * count);
  // Each answer along a redirect starts with its status line: keep only the last one's.
  if (line.starts_with("HTTP/")) {
    transfer.response.headers.clear();
  } else if (const size_t colon = line.find(':'); colon != std::string_view::npos) {
    std::string name(line.substr(0, colon));
    std::ranges::transform(name, name.begin(), [](unsigned char c) { return std::tolower(c); });
    std::string_view value = line.substr(colon + 1);
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
      value.remove_prefix(1);
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' '))
      value.remove_suffix(1);
    transfer.response.headers.emplace_back(std::move(name), std::string(value));
  }
  return size * count;
}

size_t OnBody(char* data, size_t size, size_t count, void* user) {
  auto& transfer = *static_cast<Transfer*>(user);
  const Request& request = *transfer.request;
  const size_t bytes = size * count;
  if (request.headers_only) {
    transfer.failure = "headers_only";
    return 0;
  }
  if (!transfer.decided) {
    transfer.decided = true;
    long status = 0;
    curl_easy_getinfo(transfer.easy, CURLINFO_RESPONSE_CODE, &status);
    // An error page isn't the file asked for.
    transfer.to_body = !transfer.file || status >= 400;
    if (request.on_start && status < 400) request.on_start();
    // Asked to continue, the server sent the whole file again.
    if (transfer.file && transfer.resume_from > 0 && status == 200) {
      std::fclose(transfer.file);
      transfer.file = std::fopen(request.out.c_str(), "wb");
      if (!transfer.file) {
        transfer.failure = "save_failed";
        return 0;
      }
      transfer.resume_from = 0;
    }
  }
  const std::uintmax_t total = static_cast<std::uintmax_t>(transfer.resume_from) + transfer.written;
  if (request.max_bytes > 0 && total + bytes > request.max_bytes) {
    transfer.failure = "too_large";
    return 0;
  }
  transfer.written += bytes;
  if (transfer.to_body) {
    transfer.response.body.append(data, bytes);
    return bytes;
  }
  if (std::fwrite(data, 1, bytes, transfer.file) != bytes) {
    transfer.failure = "disk_full";
    return 0;
  }
  return bytes;
}

// Has OpenSSL free a connection's 80 KB of buffers between requests: SSL_CTX_set_mode with
// SSL_MODE_RELEASE_BUFFERS, looked up since Mira only links it through libcurl.
CURLcode ReleaseIdleBuffers(CURL*, void* context, void*) {
  constexpr int kSetMode = 33;
  constexpr long kReleaseBuffers = 0x10;
  using Control = long (*)(void* context, int command, long value, void* more);
  if (const auto control = reinterpret_cast<Control>(::dlsym(RTLD_DEFAULT, "SSL_CTX_ctrl")))
    control(context, kSetMode, kReleaseBuffers, nullptr);
  return CURLE_OK;
}

bool Setup(Transfer& transfer) {
  const Request& request = *transfer.request;
  CURL* easy = curl_easy_init();
  if (!easy) return false;
  transfer.easy = easy;
  curl_easy_setopt(easy, CURLOPT_URL, request.url.c_str());
  if (!request.unix_socket.empty())
    curl_easy_setopt(easy, CURLOPT_UNIX_SOCKET_PATH, request.unix_socket.c_str());
  curl_easy_setopt(easy, CURLOPT_PRIVATE, &transfer);
  curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, transfer.error);
  curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(easy, CURLOPT_PIPEWAIT, 1L);  // wait to share an HTTP/2 connection
  curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, OnHeader);
  curl_easy_setopt(easy, CURLOPT_HEADERDATA, &transfer);
  curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, OnBody);
  curl_easy_setopt(easy, CURLOPT_WRITEDATA, &transfer);
  curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, request.follow ? 1L : 0L);
  curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 20L);
  const char* protocols = request.allow_file ? "http,https,file" : "http,https";
#if LIBCURL_VERSION_NUM >= 0x075500
  curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, protocols);
  curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
  (void)protocols;
  curl_easy_setopt(easy, CURLOPT_PROTOCOLS,
                   CURLPROTO_HTTP | CURLPROTO_HTTPS | (request.allow_file ? CURLPROTO_FILE : 0));
  curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif
  curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS,
                   static_cast<long>(request.connect_timeout.count() * 1000));
  curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, static_cast<long>(request.timeout.count() * 1000));
  if (request.stall_after.count() > 0) {
    curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, static_cast<long>(request.stall_after.count()));
  }
  if (request.max_bytes > 0)
    curl_easy_setopt(easy, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(request.max_bytes));
  if (request.compressed) curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");
  if (!request.user.empty() || !request.password.empty()) {
    curl_easy_setopt(easy, CURLOPT_HTTPAUTH, CURLAUTH_BASIC);
    curl_easy_setopt(easy, CURLOPT_USERNAME, request.user.c_str());
    curl_easy_setopt(easy, CURLOPT_PASSWORD, request.password.c_str());
  }
  if (!request.ca_file.empty()) curl_easy_setopt(easy, CURLOPT_CAINFO, request.ca_file.c_str());
  if (request.want_signer) {
    curl_easy_setopt(easy, CURLOPT_CERTINFO, 1L);
    curl_easy_setopt(easy, CURLOPT_FORBID_REUSE, 1L);
#if LIBCURL_VERSION_NUM >= 0x075700
    curl_easy_setopt(easy, CURLOPT_CA_CACHE_TIMEOUT, 0L);
#endif
  } else if (!request.trust.empty()) {
    curl_blob pem{.data = const_cast<char*>(request.trust.data()),
                  .len = request.trust.size(),
                  .flags = CURL_BLOB_COPY};
    if (curl_easy_setopt(easy, CURLOPT_CAINFO_BLOB, &pem) != CURLE_OK) {
      transfer.failure = "certificate_untrusted";
      return false;
    }
    curl_easy_setopt(easy, CURLOPT_CAPATH, nullptr);
    if (std::string_view(curl_version_info(CURLVERSION_NOW)->ssl_version).starts_with("OpenSSL"))
      curl_easy_setopt(easy, CURLOPT_SSL_CTX_FUNCTION, &ReleaseIdleBuffers);
    curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);  // 55 KB less than HTTP/2
  }

  bool agent = false;
  for (const std::string& header : request.headers) {
    agent = agent || (header.size() > 11 && strncasecmp(header.c_str(), "user-agent:", 11) == 0);
    transfer.headers = curl_slist_append(transfer.headers, header.c_str());
  }
  if (transfer.headers) curl_easy_setopt(easy, CURLOPT_HTTPHEADER, transfer.headers);
  // As the curl program did: some APIs (GitHub's) refuse a request without one.
  if (!agent) curl_easy_setopt(easy, CURLOPT_USERAGENT, "curl/" LIBCURL_VERSION);

  if (request.method == "HEAD") {
    curl_easy_setopt(easy, CURLOPT_NOBODY, 1L);
  } else if (request.method != "GET") {
    curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, request.method.c_str());
  }
  if (!request.form.empty()) {
    transfer.mime = curl_mime_init(easy);
    for (const FormField& field : request.form) {
      curl_mimepart* part = curl_mime_addpart(transfer.mime);
      curl_mime_name(part, field.name.c_str());
      curl_mime_data(part, field.value.data(), field.value.size());
      if (!field.filename.empty()) curl_mime_filename(part, field.filename.c_str());
    }
    curl_easy_setopt(easy, CURLOPT_MIMEPOST, transfer.mime);
  } else if (request.method == "POST" || request.method == "PUT" || !request.body.empty()) {
    curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE,
                     static_cast<curl_off_t>(request.body.size()));
    curl_easy_setopt(easy, CURLOPT_POSTFIELDS, request.body.data());
  }
  if (!request.cookie_jar.empty()) {
    curl_easy_setopt(easy, CURLOPT_COOKIEFILE, request.cookie_jar.c_str());
    curl_easy_setopt(easy, CURLOPT_COOKIEJAR, request.cookie_jar.c_str());
  }
  if (!request.out.empty()) {
    transfer.file = std::fopen(request.out.c_str(), transfer.resume_from > 0 ? "ab" : "wb");
    if (!transfer.file) {
      transfer.failure = "save_failed";
      return false;
    }
    if (transfer.resume_from > 0)
      curl_easy_setopt(easy, CURLOPT_RESUME_FROM_LARGE, transfer.resume_from);
  }
  return true;
}

// The address for a message: no query, which may carry a key.
std::string Shown(const std::string& url) {
  return url.substr(0, url.find_first_of("?#"));
}

void Release(Transfer& transfer) {
  if (transfer.easy) {
    curl_off_t total = 0, connect = 0, start = 0;
    curl_easy_getinfo(transfer.easy, CURLINFO_TOTAL_TIME_T, &total);
    curl_easy_getinfo(transfer.easy, CURLINFO_CONNECT_TIME_T, &connect);
    curl_easy_getinfo(transfer.easy, CURLINFO_STARTTRANSFER_TIME_T, &start);
    char* url = nullptr;
    curl_easy_getinfo(transfer.easy, CURLINFO_EFFECTIVE_URL, &url);
    if (url) transfer.response.url = url;
    char* redirect = nullptr;
    curl_easy_getinfo(transfer.easy, CURLINFO_REDIRECT_URL, &redirect);
    if (redirect) transfer.response.redirect = redirect;
    curl_easy_getinfo(transfer.easy, CURLINFO_RESPONSE_CODE, &transfer.response.status);
    if (transfer.request->want_signer) {
      curl_certinfo* chain = nullptr;
      curl_easy_getinfo(transfer.easy, CURLINFO_CERTINFO, &chain);
      // The last one sent signed the others, and is itself signed by one of the system's.
      if (chain && chain->num_of_certs > 0)
        for (const curl_slist* line = chain->certinfo[chain->num_of_certs - 1]; line;
             line = line->next)
          if (const std::string_view text = line->data; text.starts_with("Cert:"))
            transfer.response.signer = text.substr(5);
    }
    log::Debug("http {} {} {} in {} ms (first byte {} ms{})", transfer.request->method,
               Shown(transfer.request->url), transfer.response.status, total / 1000, start / 1000,
               connect == 0 ? ", reused" : "");
    curl_easy_cleanup(transfer.easy);  // writes the cookie jar
    transfer.easy = nullptr;
  }
  if (transfer.mime) curl_mime_free(transfer.mime);
  if (transfer.headers) curl_slist_free_all(transfer.headers);
  if (transfer.file && std::fclose(transfer.file) != 0 && transfer.failure.empty())
    transfer.failure = "disk_full";
  transfer.mime = nullptr;
  transfer.headers = nullptr;
  transfer.file = nullptr;
}

// One libcurl multi handle and the thread driving it, both alive only while requests come in.
class Pool {
 public:
  static Pool& Get() {
    static Pool pool;
    return pool;
  }

  // Runs every transfer (already Setup) to its end.
  void Run(const std::vector<Transfer*>& transfers) {
    std::unique_lock lock(mutex_);
    incoming_.insert(incoming_.end(), transfers.begin(), transfers.end());
    if (!running_) {
      if (thread_.joinable()) thread_.join();  // one that went idle
      running_ = true;
      thread_ = std::thread([this] { Loop(); });
    } else {
      wake_.notify_one();
      if (multi_) curl_multi_wakeup(multi_);
    }
    done_.wait(lock, [&] { return std::ranges::all_of(transfers, &Transfer::done); });
  }

  ~Pool() {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
      wake_.notify_one();
      if (multi_) curl_multi_wakeup(multi_);
    }
    if (thread_.joinable()) thread_.join();
  }

 private:
  Pool() { curl_global_init(CURL_GLOBAL_DEFAULT); }

  void Loop() {
    CURLM* multi = curl_multi_init();
    curl_multi_setopt(multi, CURLMOPT_MAX_HOST_CONNECTIONS, 6L);
    curl_multi_setopt(multi, CURLMOPT_MAXCONNECTS, 8L);
    int active = 0;
    bool closing = false;
    std::unique_lock lock(mutex_);
    multi_ = multi;
    for (;;) {
      if (active == 0 && incoming_.empty() && std::exchange(closing, false)) {
        // A connection not kept says goodbye first, and holds its memory until that's sent.
        lock.unlock();
        int running = 0;
        curl_multi_poll(multi, nullptr, 0, 200, nullptr);
        curl_multi_perform(multi, &running);
        lock.lock();
      }
      if (active == 0 && incoming_.empty()) {
        // Nothing to do: wait for work, and after a quiet minute give everything back.
        if (!wake_.wait_for(lock, kIdle, [&] { return stopping_ || !incoming_.empty(); }) ||
            stopping_)
          break;
      }
      for (Transfer* transfer : std::exchange(incoming_, {})) {
        if (curl_multi_add_handle(multi, transfer->easy) != CURLM_OK) {
          transfer->result = CURLE_FAILED_INIT;
          Release(*transfer);
          transfer->done = true;
          done_.notify_all();
          continue;
        }
        ++active;
      }
      lock.unlock();
      int running = 0;
      curl_multi_perform(multi, &running);
      std::vector<Transfer*> finished;
      int left = 0;
      while (CURLMsg* message = curl_multi_info_read(multi, &left)) {
        if (message->msg != CURLMSG_DONE) continue;
        Transfer* transfer = nullptr;
        curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE, &transfer);
        transfer->result = message->data.result;
        closing = closing || transfer->request->want_signer;
        curl_multi_remove_handle(multi, message->easy_handle);
        Release(*transfer);
        finished.push_back(transfer);
        --active;
      }
      if (finished.empty() && active > 0) curl_multi_poll(multi, nullptr, 0, 1000, nullptr);
      lock.lock();
      if (!finished.empty()) {
        for (Transfer* transfer : finished) transfer->done = true;
        done_.notify_all();
      }
      if (stopping_ && active == 0) break;
    }
    multi_ = nullptr;
    running_ = false;
    lock.unlock();
    curl_multi_cleanup(multi);  // closes the cached connections
    // TLS leaves many small freed blocks behind; give them back rather than keep them while idle.
    core::TrimHeap();
  }

  std::mutex mutex_;
  std::condition_variable wake_;  // work for the thread
  std::condition_variable done_;  // transfers finished
  std::vector<Transfer*> incoming_;
  CURLM* multi_ = nullptr;
  std::thread thread_;
  bool running_ = false;
  bool stopping_ = false;
};

std::mutex fake_mutex;
Fake fake;

bool Transient(const Transfer& transfer) {
  switch (transfer.result) {
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT:
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_GOT_NOTHING:
    case CURLE_PARTIAL_FILE:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
    case CURLE_SSL_CONNECT_ERROR:
      return true;
    case CURLE_OK: {
      const long status = transfer.response.status;
      return status == 408 || status == 429 || (status >= 500 && status != 501 && status != 505);
    }
    default:
      return false;
  }
}

// How long a server asked to be left alone (Retry-After in seconds), or a doubling delay.
std::chrono::seconds RetryDelay(const Response& response, int attempt) {
  const std::string after = response.Header("retry-after");
  if (!after.empty() && std::ranges::all_of(after, [](char c) { return c >= '0' && c <= '9'; }))
    return std::chrono::seconds(std::min(std::stoll(after.substr(0, 6)), 60LL));
  return std::chrono::seconds(std::min(1 << std::min(attempt, 4), 10));
}

// Hosts that answered 429, and until when: asking again sooner only extends the limit.
struct Cooling {
  std::chrono::steady_clock::time_point until;
  int streak = 0;  // 429s in a row, for a host that doesn't say how long
};
std::mutex cooling_mutex;
std::map<std::string, Cooling> cooling;

std::string Host(const std::string& url) {
  const std::size_t scheme = url.find("://");
  if (scheme == std::string::npos) return {};
  const std::size_t from = scheme + 3;
  return url.substr(from, url.find_first_of("/?#", from) - from);
}

// How much longer `url`'s host asked to be left alone.
std::chrono::steady_clock::duration CoolingLeft(const std::string& url) {
  const std::lock_guard lock(cooling_mutex);
  const auto found = cooling.find(Host(url));
  if (found == cooling.end()) return {};
  return std::max(found->second.until - std::chrono::steady_clock::now(),
                  std::chrono::steady_clock::duration{});
}

// After a 429 its Retry-After, else 2 s doubling with each 429 in a row up to 5 minutes; another
// answer once that has passed clears it.
void NoteAnswer(const Transfer& transfer) {
  if (transfer.result != CURLE_OK) return;
  const std::string host = Host(transfer.request->url);
  const std::lock_guard lock(cooling_mutex);
  if (transfer.response.status != 429) {
    // Not an answer sent before the 429 that is still being waited out.
    if (const auto found = cooling.find(host);
        found != cooling.end() && found->second.until <= std::chrono::steady_clock::now())
      cooling.erase(found);
    return;
  }
  Cooling& entry = cooling[host];
  entry.streak = std::min(entry.streak + 1, 8);
  auto wait = std::chrono::seconds(std::min(1 << entry.streak, 300));
  const std::string after = transfer.response.Header("retry-after");
  if (!after.empty() && after.size() <= 6 &&
      std::ranges::all_of(after, [](char c) { return c >= '0' && c <= '9'; }))
    wait = std::min(std::chrono::seconds(std::stoll(after)), std::chrono::seconds(600));
  entry.until = std::chrono::steady_clock::now() + wait;
}

Result<Response> Finish(Transfer& transfer) {
  const Request& request = *transfer.request;
  const std::string url = Shown(request.url);
  if (transfer.failure == "headers_only") {
    transfer.failure.clear();
    transfer.result = CURLE_OK;
  }
  if (transfer.failure == "certificate_untrusted" ||
      (transfer.result == CURLE_PEER_FAILED_VERIFICATION && !request.trust.empty()))
    return Err("certificate_untrusted", std::format("{} has another certificate now", url));
  if (!transfer.failure.empty()) {
    if (transfer.failure == "too_large")
      return Err("too_large", std::format("{} is larger than {} bytes", url, request.max_bytes));
    if (transfer.failure == "disk_full")
      return Err("disk_full", "not enough disk space to save the download");
    return Err("save_failed", std::format("couldn't save {}", request.out.string()));
  }
  if (transfer.result == CURLE_FILESIZE_EXCEEDED)
    return Err("too_large", std::format("{} is larger than {} bytes", url, request.max_bytes));
  if (transfer.result != CURLE_OK) {
    const char* detail = transfer.error[0] ? transfer.error : curl_easy_strerror(transfer.result);
    return Err("fetch_failed", std::format("couldn't fetch {}: {}", url, detail));
  }
  // Continuing a file that was already whole.
  if (transfer.resume_from > 0 && transfer.response.status == 416) {
    transfer.response.status = 200;
    transfer.response.body.clear();
  }
  if (request.fail_on_error && transfer.response.status >= 400) {
    std::string excerpt = transfer.response.body.substr(0, 300);
    return Err("fetch_failed", std::format("{} answered {}{}{}", url, transfer.response.status,
                                           excerpt.empty() ? "" : ": ", excerpt));
  }
  return std::move(transfer.response);
}

}  // namespace

std::string Response::Header(std::string_view name) const {
  for (const auto& [key, value] : headers) {
    if (key.size() == name.size() &&
        std::ranges::equal(key, name, [](char a, char b) { return a == std::tolower(b); }))
      return value;
  }
  return {};
}

Result<Response> Fetch(const Request& request) {
  return std::move(FetchAll({request}).front());
}

namespace {

std::vector<Result<Response>> FetchNetwork(const std::vector<Request>& requests);

}  // namespace

std::vector<Result<Response>> FetchAll(const std::vector<Request>& requests) {
  if (std::ranges::none_of(requests, cache::Eligible)) return FetchNetwork(requests);
  std::vector<Result<Response>> results(requests.size(),
                                        Result<Response>(Err("fetch_failed", "not fetched")));
  std::vector<std::optional<cache::Stored>> stored(requests.size());
  std::vector<Request> send;
  std::vector<size_t> sent;
  for (size_t i = 0; i < requests.size(); ++i) {
    Request request = requests[i];
    if (cache::Eligible(request)) {
      stored[i] = cache::Lookup(request);
      if (stored[i] && stored[i]->fresh) {
        results[i] = std::move(stored[i]->response);
        continue;
      }
      if (stored[i]) {
        const std::string etag = stored[i]->response.Header("etag");
        const std::string modified = stored[i]->response.Header("last-modified");
        if (!etag.empty()) request.headers.push_back("If-None-Match: " + etag);
        if (!modified.empty()) request.headers.push_back("If-Modified-Since: " + modified);
      }
    }
    send.push_back(std::move(request));
    sent.push_back(i);
  }
  auto answers = FetchNetwork(send);
  for (size_t k = 0; k < sent.size(); ++k) {
    const size_t i = sent[k];
    Result<Response>& answer = answers[k];
    if (!cache::Eligible(requests[i])) {
      results[i] = std::move(answer);
    } else if (answer && answer->status == 304 && stored[i]) {
      cache::Touch(requests[i]);
      results[i] = std::move(stored[i]->response);
    } else if (answer && answer->status == 200) {
      cache::Save(requests[i], *answer);
      results[i] = std::move(answer);
    } else if ((!answer || answer->status >= 400) && stored[i]) {
      results[i] = std::move(stored[i]->response);  // stale beats an error
    } else {
      results[i] = std::move(answer);
    }
  }
  return results;
}

namespace {

std::vector<Result<Response>> FetchNetwork(const std::vector<Request>& requests) {
  std::vector<Result<Response>> results(requests.size(),
                                        Result<Response>(Err("fetch_failed", "not fetched")));
  std::vector<size_t> pending;
  {
    std::lock_guard lock(fake_mutex);
    for (size_t i = 0; i < requests.size(); ++i) {
      std::optional<Result<Response>> faked = fake ? fake(requests[i]) : std::nullopt;
      if (!faked) {
        pending.push_back(i);
        continue;
      }
      if (*faked && !requests[i].out.empty()) {
        std::FILE* file = std::fopen(requests[i].out.c_str(), "wb");
        const std::string& body = (*faked)->body;
        if (!file || std::fwrite(body.data(), 1, body.size(), file) != body.size())
          faked = Err("save_failed", "couldn't save " + requests[i].out.string());
        if (file) std::fclose(file);
        if (*faked) (*faked)->body.clear();
      }
      results[i] = std::move(*faked);
    }
  }
  if (pending.empty()) return results;
  Pool& pool = Pool::Get();  // first: it sets libcurl up before any handle is made
  const auto started = std::chrono::steady_clock::now();
  std::vector<int> attempts(requests.size(), 0);
  while (!pending.empty()) {
    // A host that asked to be left alone isn't asked: a request waits for it when its retries
    // reach that far (a retry was only planned if they did), else fails now. The rest go ahead.
    std::vector<size_t> held;
    auto soonest = std::chrono::steady_clock::duration::max();
    std::erase_if(pending, [&](size_t i) {
      const Request& request = requests[i];
      const auto left = CoolingLeft(request.url);
      if (left <= std::chrono::steady_clock::duration{}) return false;
      if (attempts[i] > 0 ||
          (request.retries > 0 &&
           std::chrono::steady_clock::now() + left - started < request.retry_for)) {
        held.push_back(i);
        soonest = std::min(soonest, left);
        return true;
      }
      results[i] =
          Err("fetch_failed",
              std::format("couldn't fetch {}: the server asked to wait {} s", Shown(request.url),
                          std::chrono::ceil<std::chrono::seconds>(left).count()));
      return true;
    });
    if (pending.empty()) {
      if (held.empty()) break;
      std::this_thread::sleep_for(soonest);
      pending = std::move(held);
      continue;
    }
    std::vector<Transfer> transfers(pending.size());
    std::vector<Transfer*> running;
    for (size_t k = 0; k < pending.size(); ++k) {
      Transfer& transfer = transfers[k];
      const Request& request = requests[pending[k]];
      transfer.request = &request;
      if (attempts[pending[k]] > 0 && !request.out.empty()) {
        std::error_code ec;
        const auto size = std::filesystem::file_size(request.out, ec);
        if (!ec) transfer.resume_from = static_cast<curl_off_t>(size);
      }
      if (Setup(transfer)) {
        running.push_back(&transfer);
      } else {
        Release(transfer);
        transfer.done = true;
        if (transfer.failure.empty()) transfer.result = CURLE_FAILED_INIT;
      }
    }
    if (!running.empty()) pool.Run(running);

    std::vector<size_t> again;
    std::chrono::seconds wait{0};
    for (size_t k = 0; k < pending.size(); ++k) {
      Transfer& transfer = transfers[k];
      const size_t i = pending[k];
      const Request& request = requests[i];
      NoteAnswer(transfer);
      const bool in_time =
          std::chrono::steady_clock::now() + CoolingLeft(request.url) - started < request.retry_for;
      if (transfer.failure.empty() && Transient(transfer) && attempts[i] < request.retries &&
          in_time) {
        // A 429's wait is its host's, held above.
        if (transfer.response.status != 429)
          wait = std::max(wait, RetryDelay(transfer.response, attempts[i]));
        ++attempts[i];
        again.push_back(i);
        continue;
      }
      results[i] = Finish(transfer);
    }
    again.insert(again.end(), held.begin(), held.end());
    pending = std::move(again);
    if (!pending.empty()) std::this_thread::sleep_for(wait);
  }
  return results;
}

}  // namespace

std::string Encode(const Params& params) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  const auto add = [&out](std::string_view text) {
    for (const unsigned char c : text) {
      if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
        out += static_cast<char>(c);
      } else {
        out += '%';
        out += kHex[c >> 4];
        out += kHex[c & 0x0F];
      }
    }
  };
  for (const auto& [name, value] : params) {
    if (!out.empty()) out += '&';
    add(name);
    out += '=';
    add(value);
  }
  return out;
}

std::string WithQuery(const std::string& url, const Params& params) {
  if (params.empty()) return url;
  return url + (url.find('?') == std::string::npos ? '?' : '&') + Encode(params);
}

void SetFake(Fake replacement) {
  std::lock_guard lock(fake_mutex);
  fake = std::move(replacement);
}

}  // namespace mira::net
