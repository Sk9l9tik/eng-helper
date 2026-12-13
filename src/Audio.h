#ifndef __PRONUNCIATIONS__
#define __PRONUNCIATIONS__

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include <curl/curl.h>

// American pronunciations of words: a US recording from Wiktionary, else from
// the Cambridge Dictionary, else any Wiktionary one. index.tsv ("word\tmp3 url") is built by
// tools/fetch_dictionaries.py. The mp3 files are downloaded, for playing and
// for Anki cards: Cambridge ones to cambridge/, Wiktionary ones next to
// index.tsv.
class Pronunciations {
public:
  explicit Pronunciations(std::string dir) : dir_(std::move(dir)) {}

  // URL of the recording of `word`, empty if there is none. Thread-safe.
  // The Wiktionary index is local: a US recording there needs no request.
  std::string url(const std::string& word) {
    const std::string wiktionary = wiktionary_url(word);
    if (is_us(wiktionary))
      return wiktionary;
    {
      std::lock_guard lock(mutex_);
      if (auto it = cambridge_.find(word); it != cambridge_.end())
        return !it->second.empty() ? it->second : wiktionary;
    }
    std::optional<std::string> found = cambridge_url(word);
    if (!found) // network error: ask again next time
      return "";
    std::lock_guard lock(mutex_);
    cambridge_.emplace(word, *found);
    return !found->empty() ? *found : wiktionary;
  }

  // Path of the mp3 for `word`, downloaded if needed; empty if there is no
  // recording. Thread-safe.
  std::string fetch(const std::string& word) {
    const std::string from = url(word);
    if (from.empty())
      return "";
    const bool cambridge = from.starts_with(kCambridge);
    if (cambridge)
      std::filesystem::create_directories(dir_ + "/cambridge");
    std::string path =
        dir_ + (cambridge ? "/cambridge/" : "/") + file_name(word);
    // the card and Anki may ask for the same file at once
    std::lock_guard lock(download_mutex_);
    if (std::filesystem::exists(path))
      return path;
    return download(from, path) ? path : "";
  }

  bool has_index() const {
    return std::filesystem::exists(dir_ + "/index.tsv");
  }

private:
  static constexpr const char* kCambridge = "https://dictionary.cambridge.org";

  // "En-us-template.ogg": Commons files are named by accent
  static bool is_us(const std::string& url) {
    const size_t slash = url.rfind('/');
    if (slash == std::string::npos)
      return false;
    std::string name = url.substr(slash + 1, 6);
    for (auto& c : name)
      c = std::tolower(static_cast<unsigned char>(c));
    return name == "en-us-";
  }

  std::string wiktionary_url(const std::string& word) {
    std::call_once(loaded_, [this] { load_index(); });
    auto it = urls_.find(word);
    return it == urls_.end() ? "" : it->second;
  }

  // The first US recording on the word's page: the headword's one. An unknown
  // word redirects to the dictionary's main page, which has none. Phrasal
  // verbs are skipped: "roll out" is on the page of "roll" and has no
  // recording of its own. nullopt if the page could not be loaded.
  static std::optional<std::string> cambridge_url(const std::string& word) {
    if (word.find(' ') != std::string::npos)
      return "";
    char* escaped = curl_easy_escape(nullptr, word.c_str(), word.size());
    if (!escaped)
      return std::nullopt;
    std::string page;
    const CURLcode res =
        get(std::string(kCambridge) + "/dictionary/english/" + escaped,
            append_until_us, &page);
    curl_free(escaped);
    if (res != CURLE_OK && res != CURLE_WRITE_ERROR)
      return std::nullopt;

    const std::string source = "<source type=\"audio/mpeg\" src=\"";
    for (size_t at = page.find(source); at != std::string::npos;
         at = page.find(source, at + 1)) {
      const size_t begin = at + source.size();
      const size_t end = page.find('"', begin);
      if (end == std::string::npos)
        break;
      std::string src = page.substr(begin, end - begin);
      if (src.find("/us_pron/") != std::string::npos)
        return src.starts_with("/") ? kCambridge + src : src;
    }
    return "";
  }

  void load_index() {
    std::ifstream f(dir_ + "/index.tsv");
    std::string line;
    while (std::getline(f, line)) {
      size_t tab = line.find('\t');
      if (tab != std::string::npos)
        urls_.emplace(line.substr(0, tab), line.substr(tab + 1));
    }
  }

  // same as audio_file() in tools/fetch_dictionaries.py
  static std::string file_name(std::string word) {
    for (auto& c : word)
      if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '\'' ||
            c == '-'))
        c = '_';
    return word + ".mp3";
  }

  static size_t write_file(void* data, size_t size, size_t n, void* file) {
    return fwrite(data, size, n, static_cast<FILE*>(file)) * size;
  }

  // The page is ~400 KB, the recording is near its top: the transfer is
  // stopped once one is in (a write error)
  static size_t append_until_us(void* data, size_t size, size_t n, void* out) {
    auto* page = static_cast<std::string*>(out);
    const size_t from = page->size() > 64 ? page->size() - 64 : 0;
    page->append(static_cast<char*>(data), size * n);
    const size_t at = page->find("/us_pron/", from);
    return at != std::string::npos && page->find('"', at) != std::string::npos
               ? 0
               : size * n;
  }

  static CURLcode get(const std::string& url,
                  size_t (*write)(void*, size_t, size_t, void*), void* out) {
    // Wikimedia rejects requests without a User-Agent, Cloudflare in front of
    // Cambridge rejects ones not from a browser
    const char* agent =
        url.starts_with(kCambridge)
            ? "Mozilla/5.0 (X11; Linux x86_64; rv:140.0) Gecko/20100101 "
              "Firefox/140.0"
            : "EngHelper/1.0 (https://github.com/Sk9l9tik/eng-helper)";
    std::unique_ptr<CURL, void (*)(CURL*)> curl(curl_easy_init(),
                                                curl_easy_cleanup);
    if (!curl)
      return CURLE_FAILED_INIT;
    curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, agent);
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, write);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, out);
    return curl_easy_perform(curl.get());
  }

  static bool download(const std::string& url, const std::string& path) {
    const std::string tmp = path + ".part";
    std::unique_ptr<FILE, int (*)(FILE*)> file(fopen(tmp.c_str(), "wb"),
                                               fclose);
    if (!file)
      return false;
    const bool ok = get(url, write_file, file.get()) == CURLE_OK;
    file.reset();

    std::error_code ec;
    if (ok)
      std::filesystem::rename(tmp, path, ec);
    else
      std::filesystem::remove(tmp, ec);
    return ok && !ec;
  }

  std::string dir_;
  std::once_flag loaded_;
  std::unordered_map<std::string, std::string> urls_; // Wiktionary
  std::mutex mutex_, download_mutex_;
  // word -> recording URL, empty if Cambridge has none
  std::unordered_map<std::string, std::string> cambridge_;
};

#endif // __PRONUNCIATIONS__
