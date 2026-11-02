#include "ClaudeLookup.h"

#include <ArduinoJson.h>
#include <HalStorage.h>
#include <Logging.h>
#include <SecureHttpClient.h>
#include <WString.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#include "PluginHttp.h"

namespace {

// In the hidden folder: a .txt in the root would be listed as a book and open with the key on screen.
constexpr const char* CONFIG_PATH = "/.crosspoint/claude.txt";
constexpr size_t CONFIG_MAX_BYTES = 512;
constexpr const char* URL = "https://api.anthropic.com/v1/messages";
constexpr const char* API_VERSION = "2026-10-21";
constexpr const char* DEFAULT_MODEL = "claude-opus-5-5";

// Reply budgets: tokens the model may write, and the bytes of JSON that holds
// them plus the envelope. The device has about 40 KB to spare once TLS is up,
// so the caps stay at the size the Wiktionary pages have proven; a full
// explanation measured 7.7 KB.
constexpr int MEANING_MAX_TOKENS = 1000;
constexpr size_t MEANING_MAX_RESPONSE = 16 * 1024;
constexpr int DETAILED_MAX_TOKENS = 2000;
constexpr size_t DETAILED_MAX_RESPONSE = 24 * 1024;
// The API answers only once the whole reply is written: a detailed one took
// 22 s from a Mac, so the wait for headers must outlast that with margin.
constexpr uint32_t MEANING_TIMEOUT_MS = 60 * 1000;
constexpr uint32_t DETAILED_TIMEOUT_MS = 150 * 1000;

// The first answer lands on a small e-ink screen and in a flashcard: the sense in context first, plain text.
constexpr const char* MEANING_PROMPT =
    "You explain English words and phrases to a non-native speaker reading a novel in English. Answer in plain "
    "text, no markdown. First line: 'Headword: ' followed by the dictionary form of the word or phrase as it is "
    "used in the sentence: the infinitive for a verb, the singular for a noun, the base form for an adjective, "
    "and for an idiom the same idiom as a dictionary lists it, never a synonym or another idiom, with 'someone', "
    "'something' or 'one's' for the variable parts and no leading article (for 'pulling my leg' write 'pull "
    "someone's leg'; for 'left in his wake' write 'leave in one's wake'). Second line: the "
    "pronunciation of that headword in IPA between slashes, General American. Then a short gloss of the "
    "selection as it is used in the sentence, in simple words. Then, when useful: the literal image behind a "
    "figurative use, and the register (slang, dated, offensive, regional, formal). Keep it as short as the case "
    "allows: a sentence or two for a plain word, a short paragraph when the sense depends on context. Do not "
    "repeat the sentence.";
constexpr const char* HEADWORD_MARK = "Headword:";

// On request, the whole story.
constexpr const char* DETAILED_PROMPT =
    "You explain English to a curious non-native speaker reading a novel in English. Give a full, factual "
    "explanation of the word or phrase: its meaning in this sentence; its other senses and how they differ; "
    "where it comes from and how its use has changed; connotation and register; typical collocations with two "
    "or three example sentences; related and contrasting expressions; and any cultural or historical background "
    "from the book's setting that the usage draws on. Plain text in short paragraphs, no markdown, no headings. "
    "Say when something is uncertain or disputed.";

std::string trimmed(const std::string& s) {
  const auto notSpace = [](unsigned char c) { return !std::isspace(c); };
  const auto begin = std::find_if(s.begin(), s.end(), notSpace);
  const auto end = std::find_if(s.rbegin(), s.rend(), notSpace).base();
  return begin < end ? std::string(begin, end) : std::string();
}

// First line the key, second the model; anything after that is ignored.
bool loadConfig(std::string& key, std::string& model) {
  std::string raw;
  if (!Storage.readFileToString("CLDE", CONFIG_PATH, CONFIG_MAX_BYTES, raw)) return false;
  if (raw.compare(0, 3, "\xEF\xBB\xBF") == 0) raw.erase(0, 3);  // TextEdit's byte-order mark
  const size_t eol = raw.find('\n');
  key = trimmed(raw.substr(0, eol));
  const std::string rest = eol == std::string::npos ? std::string() : raw.substr(eol + 1);
  model = trimmed(rest.substr(0, rest.find('\n')));
  if (model.empty()) model = DEFAULT_MODEL;
  return !key.empty();
}

// Takes the "Headword: ..." line off the front of a meaning answer.
std::string takeHeadword(std::string& answer) {
  if (answer.compare(0, strlen(HEADWORD_MARK), HEADWORD_MARK) != 0) return {};
  const size_t eol = answer.find('\n');
  std::string headword = trimmed(answer.substr(strlen(HEADWORD_MARK), eol == std::string::npos ? eol : eol - strlen(HEADWORD_MARK)));
  answer.erase(0, eol == std::string::npos ? answer.size() : eol + 1);
  answer = trimmed(answer);
  return headword;
}

}  // namespace

namespace ClaudeLookup {

bool configured() {
  static bool present = false;
  if (!present) present = Storage.exists(CONFIG_PATH);
  return present;
}

Outcome ask(const std::string& text, const std::string& sentence, const std::string& book, const bool detailed,
            std::string& headword, std::string& answer, const std::function<bool()>& shouldAbort) {
  headword.clear();
  answer.clear();
  std::string key;
  std::string model;
  if (!loadConfig(key, model)) {
    LOG_ERR("CLDE", "No API key in %s", CONFIG_PATH);
    return Outcome::NoKey;
  }

  String response;
  int status;
  bool aborted = false;  // remembered: the button is long released by the time the request returns
  const auto abortCheck = [&] {
    if (!aborted && shouldAbort && shouldAbort()) aborted = true;
    return aborted;
  };
  {
    std::string body;
    // Built as JSON rather than by hand: the sentence can hold quotes and backslashes.
    JsonDocument doc;
    doc["model"] = model;
    doc["max_tokens"] = detailed ? DETAILED_MAX_TOKENS : MEANING_MAX_TOKENS;
    doc["output_config"]["effort"] = detailed ? "medium" : "low";
    doc["system"] = detailed ? DETAILED_PROMPT : MEANING_PROMPT;
    std::string question = "Word or phrase: " + text;
    if (!sentence.empty()) question += "\nSentence: " + sentence;
    if (!book.empty()) question += "\nBook: " + book;
    JsonObject message = doc["messages"].add<JsonObject>();
    message["role"] = "user";
    message["content"] = question;
    serializeJson(doc, body);
    doc.clear();

    const pluginhttp::Headers headers = {
        {"Content-Type", "application/json"}, {"x-api-key", key}, {"anthropic-version", API_VERSION}};
    // The session and its TLS buffers are gone before the reply is parsed below.
    freeink::SecureHttpClient session;
    status = pluginhttp::request(&session, URL, "POST", body, headers, response,
                                 detailed ? DETAILED_MAX_RESPONSE : MEANING_MAX_RESPONSE, nullptr, abortCheck,
                                 detailed ? DETAILED_TIMEOUT_MS : MEANING_TIMEOUT_MS);
  }
  if (aborted) return Outcome::Aborted;
  if (status < 0) return Outcome::Failed;

  JsonDocument filter;
  filter["content"][0]["type"] = true;
  filter["content"][0]["text"] = true;
  filter["stop_reason"] = true;
  filter["error"]["message"] = true;
  JsonDocument reply;
  const DeserializationError err =
      deserializeJson(reply, response.begin(), response.length(), DeserializationOption::Filter(filter));
  response = String();  // the filtered document holds all that is needed
  if (err) {
    LOG_ERR("CLDE", "JSON: %s", err.c_str());
    return Outcome::Failed;
  }
  if (status != 200) {
    answer = reply["error"]["message"] | "";
    LOG_ERR("CLDE", "HTTP %d: %s", status, answer.c_str());
    return answer.empty() ? Outcome::Failed : Outcome::Rejected;
  }
  const char* stop = reply["stop_reason"] | "";
  if (!detailed && strcmp(stop, "max_tokens") == 0) {
    // A meaning cut off mid-sentence would be logged as the card's definition: ask again instead.
    LOG_ERR("CLDE", "Meaning ran past max_tokens");
    return Outcome::CutShort;
  }
  // The reply may open with a (blank) thinking block: the first text block is the answer.
  for (const JsonObjectConst block : reply["content"].as<JsonArrayConst>()) {
    if (strcmp(block["type"] | "", "text") == 0) {
      answer = trimmed(block["text"] | "");
      break;
    }
  }
  if (!answer.empty()) {
    if (!detailed) headword = takeHeadword(answer);
    if (!answer.empty()) return Outcome::Answered;
  }
  LOG_ERR("CLDE", "No text in the reply, stop_reason %s", stop);
  return strcmp(stop, "refusal") == 0 ? Outcome::Declined : Outcome::CutShort;
}

}  // namespace ClaudeLookup
