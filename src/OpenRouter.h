#ifndef __OPENROUTER_CLIENT__
#define __OPENROUTER_CLIENT__

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "Dictionary.h" // Sense
#include "LLM.h" // escape_json, json_string_field, OllamaClient::explain_prompt

// The daily limit of the free models is reached: it is for all of them, other
// models fail the same way (see OpenRouterClient::complete)
struct QuotaExceeded : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// A free model on OpenRouter for the definitions and "↻": much better than
// the local one and needs no memory. Key from OPENROUTER_API_KEY, else from
// ~/.config/EngHelper/openrouter.key (a hotkey of the compositor starts the
// app without the shell's variables); without it configured() is false and
// the local model is used. Without --local the
// local model is not used at all.
class OpenRouterClient {
public:
  OpenRouterClient() {
    std::string key;
    if (const char* env = std::getenv("OPENROUTER_API_KEY"); env && *env)
      key = env;
    else
      key = key_from_file();
    if (!key.empty())
      auth_ = "Authorization: Bearer " + key;
    load_order();
  }

  bool configured() const { return !auth_.empty(); }
  // configured and the daily limit is not reached (or was reached an hour
  // ago and may be over)
  bool available() const {
    return configured() &&
           std::chrono::steady_clock::now().time_since_epoch().count() >=
               limited_until_.load();
  }

  // Same answer as OllamaClient::explain: "DEFINITION: ...\nSTYLE: ...".
  // Thread-safe. If `cancelled` returns true, throws RequestCancelled.
  std::string explain(const std::string& word, const std::string& pos,
                      const std::string& text,
                      std::function<bool()> cancelled = {}) const {
    return complete(OllamaClient::message(
                        "user", OllamaClient::explain_prompt(word, pos, text)),
                    "0", std::move(cancelled), [](const std::string& answer) {
                      return answer.find("DEFINITION:") != std::string::npos;
                    });
  }

  std::string aligned(const std::string& text, const std::string& translation,
                      const std::string& word,
                      std::function<bool()> cancelled = {}) const {
    return complete(OllamaClient::message(
                        "user", OllamaClient::alignment_prompt(text, translation, word)),
                    "0", std::move(cancelled), [](const std::string&) { return true; });
  }

  // Translation of `text` (the word in **…**), unlike `previous` if there
  // are any, as in OllamaClient::translate. Thread-safe.
  std::string translate(const std::string& text,
                        const std::vector<std::string>& previous,
                        std::function<bool()> cancelled = {}) const {
    // "Get my **ducks** in a row" came out as "Выстройте моих **уток** в
    // ряд", with "row" marked as "Приведи мои дела в **порядок**"
    std::string messages = OllamaClient::message(
        "user", OllamaClient::prompt +
                    "The ** marks only show which word the reader asks "
                    "about: translate the text exactly as you would without "
                    "them. If the marked word is part of an idiom, phrasal "
                    "verb or set expression, translate the expression by its "
                    "meaning, not word for word (\"It's raining **cats** and "
                    "dogs\" is \"**Льёт как из ведра**\"), and put the ** "
                    "marks around the translation of the whole expression. "
                    "Otherwise keep the ** marks around the translation of "
                    "the marked words.\n\n" +
                    text);
    for (const auto& t : previous)
      messages += "," + OllamaClient::message("assistant", t) + "," +
                  OllamaClient::message("user", OllamaClient::retry_prompt);
    // Russian: 0xD0/0xD1 lead the UTF-8 of Cyrillic letters
    return complete(messages, previous.empty() ? "0" : "0.3",
                    std::move(cancelled), [](const std::string& answer) {
                      return answer.find('\xD0') != std::string::npos ||
                             answer.find('\xD1') != std::string::npos;
                    });
  }

  // Russian translations of `word` for when the dictionary has none: a sense
  // a line, "adjective: тревожный, беспокойный". Thread-safe.
  std::vector<Sense>
  word_translations(const std::string& word, const std::string& pos,
                    const std::string& text,
                    std::function<bool()> cancelled = {}) const {
    const std::string prompt =
        "Give the Russian translations of the English " +
        (pos.empty() ? std::string("word") : pos) + " \"" + word +
        "\" as a dictionary would: its 1-3 most common meanings, most common "
        "first, one line each, in the form \"part of speech: перевод, "
        "перевод\" (part of speech in English: noun, verb, adjective, "
        "adverb...). The word is from this sentence: \"" +
        text + "\"\nAnswer only with the lines.";
    const std::string answer =
        complete(OllamaClient::message("user", prompt), "0",
                 std::move(cancelled), [](const std::string& answer) {
                   return answer.find('\xD0') != std::string::npos ||
                          answer.find('\xD1') != std::string::npos;
                 });
    std::vector<Sense> out;
    size_t from = 0;
    while (from < answer.size() && out.size() < 3) {
      size_t nl = answer.find('\n', from);
      std::string line = answer.substr(
          from, nl == std::string::npos ? std::string::npos : nl - from);
      from = nl == std::string::npos ? answer.size() : nl + 1;
      // "1. ", "- ", "**"
      std::erase(line, '*');
      line.erase(0, line.find_first_not_of(" -.0123456789"));
      Sense sense;
      if (size_t colon = line.find(':'); colon != std::string::npos) {
        sense.pos = trim(line.substr(0, colon));
        line = line.substr(colon + 1);
      }
      for (size_t at = 0; at <= line.size();) {
        size_t comma = line.find_first_of(",;", at);
        std::string t = trim(line.substr(
            at, comma == std::string::npos ? std::string::npos : comma - at));
        if (!t.empty())
          sense.translations.push_back(t);
        if (comma == std::string::npos)
          break;
        at = comma + 1;
      }
      if (!sense.translations.empty())
        out.push_back(std::move(sense));
    }
    return out;
  }

private:
  static std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r.");
    if (a == std::string::npos)
      return "";
    return s.substr(a, s.find_last_not_of(" \t\r.") - a + 1);
  }

  static std::string key_from_file() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    const std::string dir =
        xdg && *xdg ? xdg : std::string(home ? home : "") + "/.config";
    std::ifstream f(dir + "/EngHelper/openrouter.key");
    std::string key;
    std::getline(f, key);
    return trim(key);
  }

  // `messages`: comma-separated OllamaClient::message() objects.
  // `temperature` as text: Qt sets the locale, std::to_string gives "0,3".
  // The models are asked in their order, each next one if the previous ones
  // have not answered in kHedge or have failed: a free model is often
  // rate-limited (429 for everyone on the free pool) or thinks for 10 s and
  // more. The first answer that is `valid` is taken, the other requests are
  // dropped: openrouter/free may pick a safety model, which answers "User
  // Safety: safe". Throws the last error if none answers. A model that failed
  // or was overtaken by a later one goes to the end of the order (demote).
  // "free-models-per-day" of any model throws QuotaExceeded at once, and
  // until available() again
  std::string
  complete(const std::string& messages, const char* temperature,
           const std::function<bool()>& cancelled,
           const std::function<bool(const std::string&)>& valid) const {
    constexpr auto kHedge = std::chrono::seconds(2);
    struct State {
      std::mutex m;
      std::condition_variable cv;
      std::string answer, error;
      size_t failed = 0;
      bool done = false;
      std::string winner;
      std::set<std::string> finished;
      bool quota = false;
    };
    if (!available())
      throw QuotaExceeded("OpenRouter: free-models-per-day");
    const std::vector<std::string> models = order();
    auto state = std::make_shared<State>();
    auto launch = [&](const std::string& model) {
      std::thread([this, state, model, messages,
                   temperature = std::string(temperature), cancelled, valid] {
        std::string answer, error;
        try {
          answer = complete(model, messages, temperature.c_str(),
                            [state, cancelled] {
                              return state->done || (cancelled && cancelled());
                            });
          if (!valid(answer)) {
            error = "OpenRouter " + model +
                    ": not an answer: " + answer.substr(0, 60);
            std::cerr << error << "\n";
            answer.clear();
          }
        } catch (const RequestCancelled&) {
          error = "cancelled";
        } catch (const std::exception& e) {
          error = "OpenRouter " + model + ": " + e.what();
          std::cerr << error << "\n";
        }
        const bool quota =
            error.find("free-models-per-day") != std::string::npos;
        if (answer.empty() && error != "cancelled" && !quota)
          demote(model);
        std::lock_guard lock(state->m);
        state->quota |= quota;
        state->finished.insert(model);
        if (answer.empty()) {
          ++state->failed;
          state->error = error;
        }
        else if (!state->done) {
          state->answer = answer;
          state->winner = model;
          state->done = true;
        }
        state->cv.notify_all();
      }).detach();
    };

    std::unique_lock lock(state->m);
    size_t launched = 0;
    auto next_at = std::chrono::steady_clock::now();
    while (true) {
      if (!state->answer.empty()) {
        // still thinking when a later model has answered
        for (size_t i = 0; i < launched && models[i] != state->winner; ++i)
          if (!state->finished.count(models[i]))
            demote(models[i]);
        return state->answer;
      }
      if (cancelled && cancelled()) {
        state->done = true;
        throw RequestCancelled();
      }
      if (state->quota) {
        state->done = true;
        limited_until_ = (std::chrono::steady_clock::now() + kQuotaPause)
                             .time_since_epoch()
                             .count();
        throw QuotaExceeded(state->error);
      }
      const auto now = std::chrono::steady_clock::now();
      if (launched < models.size() &&
          (now >= next_at || state->failed == launched)) {
        launch(models[launched++]);
        next_at = now + kHedge;
      }
      else if (state->failed == models.size()) {
        throw std::runtime_error(state->error);
      }
      // woken by an answer or a failure; `cancelled` is polled
      state->cv.wait_for(lock, std::chrono::milliseconds(100));
    }
  }

  std::string complete(const std::string& model, const std::string& messages,
                       const char* temperature,
                       std::function<bool()> cancelled) const {
    // reasoning off: the free models think for 200-900 tokens, 5-10 s
    const std::string body = R"({"model":")" + model + R"(","temperature":)" +
                             temperature +
                             R"(,"reasoning":{"enabled":false},"messages":[)" +
                             messages + "]}";

    long status = 0;
    const std::string response = post(body, status, std::move(cancelled));
    // {"choices":[{"message":{"role":"assistant","content":"..."}}]}
    // {"error":{"message":"...","code":429}}
    const std::string content = json_string_field(response, "content");
    if (status != 200 || content.empty()) {
      std::string message = json_string_field(response, "message");
      throw std::runtime_error(
          message.empty() ? "HTTP " + std::to_string(status) : message);
    }
    return content;
  }

  static size_t write(void* data, size_t size, size_t n, void* out) {
    static_cast<std::string*>(out)->append(static_cast<char*>(data), size * n);
    return size * n;
  }

  static int progress(void* clientp, curl_off_t, curl_off_t, curl_off_t,
                      curl_off_t) {
    auto* cancelled = static_cast<std::function<bool()>*>(clientp);
    return (*cancelled && (*cancelled)()) ? 1 : 0;
  }

  std::string post(const std::string& body, long& status,
                   std::function<bool()> cancelled) const {
    std::unique_ptr<CURL, void (*)(CURL*)> curl(curl_easy_init(),
                                                curl_easy_cleanup);
    if (!curl)
      throw std::runtime_error("Ошибка инициализации CURL");
    curl_slist* list =
        curl_slist_append(nullptr, "Content-Type: application/json");
    list = curl_slist_append(list, auth_.c_str());
    std::unique_ptr<curl_slist, void (*)(curl_slist*)> headers(
        list, curl_slist_free_all);

    std::string response;
    curl_easy_setopt(curl.get(), CURLOPT_URL,
                     "https://openrouter.ai/api/v1/chat/completions");
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, write);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, progress);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &cancelled);
    curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
    // the next models are asked meanwhile (see complete)
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 30L);

    CURLcode res = curl_easy_perform(curl.get());
    if (res == CURLE_ABORTED_BY_CALLBACK)
      throw RequestCancelled();
    if (res != CURLE_OK)
      throw std::runtime_error(curl_easy_strerror(res));
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    return response;
  }

  std::vector<std::string> order() const {
    std::lock_guard lock(order_m_);
    return models_;
  }

  // `model` to the end of the order; the order is saved for the next runs
  void demote(const std::string& model) const {
    std::lock_guard lock(order_m_);
    const auto it = std::find(models_.begin(), models_.end(), model);
    if (it == models_.end() || it + 1 == models_.end())
      return;
    std::rotate(it, it + 1, models_.end());
    std::error_code ec;
    std::filesystem::create_directories(order_path().parent_path(), ec);
    std::ofstream f(order_path());
    for (const auto& m : models_)
      f << m << "\n";
  }

  // the saved order, if it has the same models: a changed list starts anew
  void load_order() {
    std::ifstream f(order_path());
    std::vector<std::string> saved;
    for (std::string line; std::getline(f, line);)
      if (!line.empty())
        saved.push_back(line);
    if (std::is_permutation(saved.begin(), saved.end(), models_.begin(),
                            models_.end()))
      models_ = std::move(saved);
  }

  static std::filesystem::path order_path() {
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    const char* home = std::getenv("HOME");
    const std::string dir =
        xdg && *xdg ? xdg : std::string(home ? home : "") + "/.cache";
    return dir + "/EngHelper/openrouter_order";
  }

  // asked again after the daily limit in this long
  static constexpr auto kQuotaPause = std::chrono::hours(1);

  std::string auth_;
  // steady_clock ticks; 0 if the limit is not reached
  mutable std::atomic<std::chrono::steady_clock::rep> limited_until_{0};
  mutable std::mutex order_m_;
  // asked in this order (see complete), failing ones moved to the end
  mutable std::vector<std::string> models_ = {
      "nvidia/nemotron-3.5-lightning:free",
      "nvidia/nemotron-3-nano-omni-30b-a3b-reasoning:free",
      "nvidia/nemotron-3.5-super-vl:free",
      "google/gemma-4-31b-it:free", "openrouter/free"};
};

#endif // __OPENROUTER_CLIENT__
