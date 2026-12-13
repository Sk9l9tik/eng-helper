#ifndef __YANDEX_TRANSLATE__
#define __YANDEX_TRANSLATE__

#include <curl/curl.h>

#include <cstdio>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>

#include "LLM.h" // json_string_at, json_string_field

// Yandex Translate as the browser's page translation uses it: no key, the id
// is any random hex per session. Answer:
// {"code":200,"lang":"en-ru","text":["..."]}
// If it fails the local model translates.
class YandexTranslator {
public:
  YandexTranslator() {
    std::random_device rd;
    std::mt19937_64 gen(rd());
    char buf[33];
    std::snprintf(buf, sizeof buf, "%016llx%016llx",
                  (unsigned long long)gen(), (unsigned long long)gen());
    id_ = buf;
  }

  // English HTML -> Russian HTML. Tags are carried over to the words they
  // wrap: "I will <b>impart</b> the arts" -> "Я буду <b>обучать</b>
  // искусству", so the translation of a word is found exactly. Thread-safe.
  std::string translate_html(const std::string& html) const {
    long status = 0;
    const std::string response = get(html, status);
    const size_t at = response.find("\"text\":[\"");
    if (status != 200 || at == std::string::npos) {
      std::string message = json_string_field(response, "message");
      throw std::runtime_error("Yandex Translate: " +
                               (message.empty() ? "HTTP " +
                                                      std::to_string(status)
                                                : message));
    }
    return json_string_at(response, at + 9);
  }

private:
  static size_t write(void* data, size_t size, size_t n, void* out) {
    static_cast<std::string*>(out)->append(static_cast<char*>(data), size * n);
    return size * n;
  }

  std::string get(const std::string& text, long& status) const {
    std::unique_ptr<CURL, void (*)(CURL*)> curl(curl_easy_init(),
                                                curl_easy_cleanup);
    if (!curl)
      throw std::runtime_error("Ошибка инициализации CURL");
    std::unique_ptr<char, void (*)(void*)> escaped(
        curl_easy_escape(curl.get(), text.c_str(), int(text.size())),
        curl_free);
    const std::string url =
        "https://translate.yandex.net/api/v1/tr.json/translate?"
        "translateMode=context&srv=yabrowser&lang=en-ru&format=html&id=" +
        id_ + "-0-0&text=" + escaped.get();

    std::string response;
    curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, write);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 10L);

    CURLcode res = curl_easy_perform(curl.get());
    if (res != CURLE_OK)
      throw std::runtime_error("Yandex Translate: " +
                               std::string(curl_easy_strerror(res)));
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    return response;
  }

  std::string id_;
};

#endif // __YANDEX_TRANSLATE__
