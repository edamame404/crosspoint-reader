#include "OnlineLookupActivity.h"

#include <ArduinoJson.h>
#include <EpdFontFamily.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalMemory.h>
#include <Logging.h>
#include <Memory.h>
#include <SecureHttpClient.h>
#include <WString.h>
#include <WiFi.h>
#include <esp_wifi.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#include "CrossPointSettings.h"
#include "DictionaryDefinitionActivity.h"
#include "ReaderUtils.h"
#include "SilentRestart.h"
#include "activities/ActivityManager.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/UITheme.h"
#include "network/HttpDownloader.h"
#include "network/WifiPowerSaveGuard.h"
#include "util/ClaudeLookup.h"
#include "util/Dictionary.h"
#include "util/PluginHttp.h"
#include "util/VocabularyLog.h"

namespace {

constexpr const char* WIKTIONARY = "en.wiktionary.org";
constexpr const char* WIKIPEDIA = "en.wikipedia.org";
// A phrase or rare word has a small page; common words are in the card's
// dictionary and never get here. Past the cap the request reports -1 and the
// site's search, whose extract is cut to EXTRACT_CHARS, takes over.
constexpr size_t WIKTIONARY_MAX_RESPONSE = 24 * 1024;
constexpr size_t WIKIPEDIA_MAX_RESPONSE = 12 * 1024;
constexpr size_t EXTRACT_CHARS = 4000;
constexpr size_t EXTRACT_MAX_RESPONSE = 20 * 1024;  // 4000 characters of UTF-8 plus the envelope
constexpr size_t MAX_SENSES_PER_POS = 8;
constexpr size_t MAX_SUMMARY_BYTES = 900;  // fits one field of the vocabulary file

std::string restUrl(const char* site, const char* endpoint, const std::string& title) {
  std::string path = title;
  std::replace(path.begin(), path.end(), ' ', '_');
  return std::string("https://") + site + "/api/rest_v1/page/" + endpoint + "/" + pluginhttp::urlEncodeQuery(path) +
         "?redirect=true";
}

// MediaWiki Action API: the best search hit's plain-text extract in one request.
std::string searchUrl(const char* site, const std::string& query, const bool intro) {
  std::string url = std::string("https://") + site +
                    "/w/api.php?action=query&format=json&formatversion=2&redirects=1"
                    "&generator=search&gsrlimit=1&gsrnamespace=0&prop=extracts&explaintext=1&exlimit=1&exchars=" +
                    std::to_string(EXTRACT_CHARS);
  if (intro) url += "&exintro=1";
  return url + "&gsrsearch=" + pluginhttp::urlEncodeQuery(query);
}

int get(freeink::SecureHttpClient& session, const std::string& url, String& body, const size_t maxResponse) {
  const pluginhttp::Headers headers = {{"Accept", "application/json"}};
  return pluginhttp::request(&session, url, "GET", "", headers, body, maxResponse);
}

void appendEscaped(std::string& out, const char* s) {
  for (; *s; ++s) {
    switch (*s) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      default:
        out += *s;
    }
  }
}

// Plain text with paragraph breaks, as Claude writes it.
void appendEscapedLines(std::string& out, const std::string& text) {
  size_t start = 0;
  while (start <= text.size()) {
    const size_t eol = std::min(text.find('\n', start), text.size());
    appendEscaped(out, text.substr(start, eol - start).c_str());
    if (eol == text.size()) break;
    out += "<br>";
    start = eol + 1;
  }
}

// Wiktionary definitions arrive as HTML with links and spans: keep the text,
// decode the common entities, collapse whitespace. Inline <style> blocks
// (".mw-parser-output .defdate{...}") are dropped whole, text included.
std::string plainText(const char* html) {
  std::string out;
  if (!html) return out;
  struct Entity {
    const char* name;
    char ch;
  };
  static constexpr Entity ENTITIES[] = {{"&amp;", '&'},  {"&lt;", '<'},    {"&gt;", '>'},
                                        {"&quot;", '"'}, {"&#39;", '\''}, {"&nbsp;", ' '}};
  bool inTag = false;
  bool space = true;
  for (const char* p = html; *p; ++p) {
    if (*p == '<') {
      if (strncasecmp(p, "<style", 6) == 0) {
        const char* end = strcasestr(p, "</style>");
        if (!end) break;
        p = end + strlen("</style>") - 1;
        continue;
      }
      inTag = true;
      continue;
    }
    if (inTag) {
      if (*p == '>') inTag = false;
      continue;
    }
    char c = *p;
    if (c == '&') {
      for (const auto& e : ENTITIES) {
        const size_t n = strlen(e.name);
        if (strncmp(p, e.name, n) == 0) {
          c = e.ch;
          p += n - 1;
          break;
        }
      }
    }
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
      if (!space) out += ' ';
      space = true;
    } else {
      out += c;
      space = false;
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

// "plural of fly in the ointment", "simple past tense and past participle of
// run": the base entry is the one worth reading. Returns it, or "" when the
// sense is not a form-of line.
std::string formOfTarget(const std::string& sense) {
  static constexpr const char* MARKERS[] = {"plural", "form",       "spelling",    "participle", "tense",
                                            "past",   "inflection", "indicative", "misspelling"};
  const size_t of = sense.find(" of ");
  if (of == std::string::npos || of > 60) return {};
  std::string head = sense.substr(0, of);
  std::transform(head.begin(), head.end(), head.begin(), [](unsigned char c) { return std::tolower(c); });
  if (head.rfind("a ", 0) == 0 || head.rfind("an ", 0) == 0 || head.rfind("the ", 0) == 0) return {};
  const bool marked = std::any_of(std::begin(MARKERS), std::end(MARKERS), [&](const char* m) {
    const size_t n = strlen(m);
    return head.size() >= n && head.compare(head.size() - n, n, m) == 0;
  });
  if (!marked) return {};
  std::string target = sense.substr(of + 4);
  target.erase(std::min(target.size(), target.find_first_of(".:;(")));
  while (!target.empty() && target.back() == ' ') target.pop_back();
  return target;
}

// Plain-text digest for the vocabulary file, cut at a UTF-8 boundary.
void appendSummary(std::string& summary, const std::string& piece) {
  if (piece.empty() || summary.size() >= MAX_SUMMARY_BYTES) return;
  if (!summary.empty()) summary += "; ";
  summary.append(piece, 0, std::min(piece.size(), MAX_SUMMARY_BYTES - summary.size()));
  while (!summary.empty() && (static_cast<unsigned char>(summary.back()) & 0xC0) == 0x80) summary.pop_back();
  if (!summary.empty() && static_cast<unsigned char>(summary.back()) >= 0xC0) summary.pop_back();
}

// A TextExtracts extract: lines, with "== Language ==" and "=== Section ==="
// headings on Wiktionary. Keeps the first language (English when the word has
// an English entry) and drops the sections that are not about meaning.
void appendExtract(std::string& html, std::string& summary, const std::string& text) {
  static constexpr const char* SKIPPED[] = {"Pronunciation", "Alternative forms", "Anagrams",       "References",
                                            "Further reading", "Translations",    "See also",       "Declension",
                                            "Conjugation",     "Inflection",      "Derived terms",  "Related terms",
                                            "Descendants",     "Hyponyms",        "Hypernyms",      "Coordinate terms"};
  bool skipping = false;
  bool language = false;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    if (end == std::string::npos) end = text.size();
    std::string line = text.substr(pos, end - pos);
    pos = end + 1;
    while (!line.empty() && line.back() == ' ') line.pop_back();
    const size_t first = line.find_first_not_of(' ');
    if (first == std::string::npos) continue;
    line.erase(0, first);

    if (line.front() == '=') {
      const size_t level = line.find_first_not_of('=');
      std::string name = line.substr(level, line.size() - 2 * level);
      name.erase(0, name.find_first_not_of(' '));
      while (!name.empty() && name.back() == ' ') name.pop_back();
      if (level == 2) {
        if (language) break;  // a second language: done
        language = true;
        skipping = false;
        if (name == "English") continue;
      } else {
        skipping = std::any_of(std::begin(SKIPPED), std::end(SKIPPED), [&](const char* s) { return name == s; });
        if (skipping) continue;
      }
      if (!html.empty()) html += "<br>";
      html += "<i>";
      appendEscaped(html, name.c_str());
      html += "</i><br>";
      continue;
    }
    if (skipping) continue;
    appendEscaped(html, line.c_str());
    html += "<br>";
    appendSummary(summary, line);
  }
}

}  // namespace

void OnlineLookupActivity::onEnter() {
  Activity::onEnter();
  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
  requestUpdate();

  if (WiFi.status() == WL_CONNECTED) {
    onWifiSelectionComplete(true);
    return;
  }
  startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                         [this](const ActivityResult& result) { onWifiSelectionComplete(!result.isCancelled); });
}

void OnlineLookupActivity::onExit() {
  Activity::onExit();
  // The reader was released to make room for WiFi; a pristine heap is the
  // fastest way back into the book (same as KOReader sync).
  WiFi.disconnect(false);
  delay(30);
  silentRestartToReader();
}

void OnlineLookupActivity::onWifiSelectionComplete(const bool success) {
  if (!success) {
    returnToReader();
    return;
  }
  // Modem sleep adds multi-second stalls that surface as HTTP timeouts.
  WiFi.setSleep(false);
  setStatus(source == OnlineLookupResult::Source::Claude ? StrId::STR_ONLINE_ASKING_CLAUDE
                                                         : StrId::STR_ONLINE_SEARCHING_WIKTIONARY);
  searchPending = true;
}

// Powers the radio down through the Arduino layer, so that a later
// WiFi.mode(WIFI_STA) in the picker brings it back; a bare esp_wifi_stop()
// leaves the layer believing the station is still up.
void OnlineLookupActivity::radioOff() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

void OnlineLookupActivity::setStatus(const StrId next) {
  RenderLock lock;
  step = Step::Searching;
  status = next;
  requestUpdate();
}

void OnlineLookupActivity::loop() {
  if (searchPending) {
    searchPending = false;
    search();
    return;
  }
  if (pending != Pending::None) {
    const Pending wanted = pending;
    pending = Pending::None;
    if (WiFi.status() != WL_CONNECTED) {
      // The radio was dropped while the last answer was read: join again
      // (saved network, else the picker), then ask on the next loop.
      startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                             [this, wanted](const ActivityResult& result) {
                               if (result.isCancelled) {
                                 returnToReader();
                                 return;
                               }
                               WiFi.setSleep(false);
                               setStatus(StrId::STR_ONLINE_ASKING_CLAUDE);
                               pending = wanted;
                             });
      return;
    }
    askFollowUp(wanted == Pending::Detailed);
    return;
  }
  if (step == Step::Message && (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
                                mappedInput.wasReleased(MappedInputManager::Button::Confirm))) {
    returnToReader();
  }
}

// The floor HttpDownloader requires for TLS: a failed allocation inside it
// aborts the device, so refuse early instead. The reply caps (24 KB at most)
// are sized so that this floor has covered them in practice.
bool OnlineLookupActivity::heapAllowsRequest() const {
  const auto heap = HalMemory::getDefaultHeap();
  if (heap.freeBytes >= HttpDownloader::MIN_TLS_FREE_HEAP && heap.largestBlockBytes >= HttpDownloader::MIN_TLS_MAX_ALLOC) {
    return true;
  }
  LOG_ERR("ONLN", "Low heap for TLS: free %u, largest block %u", static_cast<unsigned>(heap.freeBytes),
          static_cast<unsigned>(heap.largestBlockBytes));
  return false;
}

void OnlineLookupActivity::search() {
  if (!heapAllowsRequest()) {
    fail(StrId::STR_DICT_LOW_MEMORY);
    return;
  }

  // Wiktionary titles are case-sensitive: the text as selected first, then lowercase.
  const std::string title = Dictionary::trimWord(text.c_str());
  const std::string lower = Dictionary::cleanWord(title.c_str());
  if (lower.empty()) {
    fail(StrId::STR_ONLINE_NOT_FOUND);
    return;
  }
  requestUpdateAndWait();  // paint the status popup before blocking on the network

  std::string headword;
  std::string html;
  std::string summary;
  bool found = false;
  {
    // One TLS session for every attempt: repeated handshakes fragment the heap.
    WifiPowerSaveGuard psGuard;
    freeink::SecureHttpClient session;
    found = source == OnlineLookupResult::Source::Claude
                ? askClaude(session, title, false, headword, html, summary)
                : searchWeb(session, title, lower, headword, html, summary);
  }
  const bool claude = source == OnlineLookupResult::Source::Claude;
  radioOff();  // the result may sit on screen for minutes; a follow-up joins again

  if (!found && claude && !html.empty()) {
    showResult(std::move(headword), std::move(html), Offer::Nothing);  // the API's own message; nothing to log
    return;
  }
  if (!found) {
    fail(claude || lastStatus < 0 ? StrId::STR_CONNECTION_FAILED : StrId::STR_ONLINE_NOT_FOUND);
    return;
  }
  VocabularyLog::append(lower, headword, sentence, summary);
  showResult(std::move(headword), std::move(html), claude ? Offer::More : Offer::Claude);
}

void OnlineLookupActivity::askFollowUp(const bool detailed) {
  if (!heapAllowsRequest()) {
    fail(StrId::STR_DICT_LOW_MEMORY);
    return;
  }
  const std::string title = Dictionary::trimWord(text.c_str());
  requestUpdateAndWait();  // the status popup was set when the question was chosen

  std::string headword;
  std::string html;
  std::string summary;
  bool found = false;
  {
    WifiPowerSaveGuard psGuard;
    freeink::SecureHttpClient session;
    found = askClaude(session, title, detailed, headword, html, summary);
  }
  radioOff();
  if (!found) {
    if (html.empty()) {
      fail(StrId::STR_CONNECTION_FAILED);
    } else {
      showResult(std::move(headword), std::move(html), Offer::Nothing);
    }
    return;
  }
  if (detailed) {
    showResult(std::move(headword), std::move(html), Offer::Nothing);
    return;
  }
  // The meaning in context replaces the web entry on the flashcard: logged after it, so it wins.
  VocabularyLog::append(Dictionary::cleanWord(title.c_str()), headword, sentence, summary);
  showResult(std::move(headword), std::move(html), Offer::More);
}

bool OnlineLookupActivity::searchWeb(freeink::SecureHttpClient& session, const std::string& title,
                                     const std::string& lower, std::string& headword, std::string& html,
                                     std::string& summary) {
  bool found = fetchWiktionary(session, title, headword, html, summary);
  if (!found && lastStatus == 404 && lower != title) {
    found = fetchWiktionary(session, lower, headword, html, summary);
  }
  if (found && !formOf.empty() && formOf != headword) {
    // "flies in the ointment" is only "plural of fly in the ointment": read that entry.
    std::string baseHeadword;
    std::string baseHtml;
    std::string baseSummary;
    if (fetchWiktionary(session, formOf, baseHeadword, baseHtml, baseSummary)) {
      headword = std::move(baseHeadword);
      html = std::move(baseHtml);
      summary = std::move(baseSummary);
    }
  }
  if (!found) found = fetchExtract(session, WIKTIONARY, lower, false, headword, html, summary);
  if (!found) {
    setStatus(StrId::STR_ONLINE_SEARCHING_WIKIPEDIA);
    requestUpdateAndWait();
    found = fetchWikipedia(session, title, headword, html, summary);
    if (!found) found = fetchExtract(session, WIKIPEDIA, lower, true, headword, html, summary);
  }
  return found;
}

bool OnlineLookupActivity::askClaude(freeink::SecureHttpClient& session, const std::string& title,
                                     const bool detailed, std::string& headword, std::string& html,
                                     std::string& summary) {
  using Outcome = ClaudeLookup::Outcome;
  std::string answer;
  const Outcome outcome = ClaudeLookup::ask(session, title, sentence, VocabularyLog::book(), detailed, answer);
  html.clear();
  if (outcome != Outcome::Answered) {
    headword = I18N.get(StrId::STR_ONLINE_CLAUDE);
    switch (outcome) {
      case Outcome::NoKey:
        appendEscaped(html, I18N.get(StrId::STR_ONLINE_CLAUDE_NO_KEY));
        break;
      case Outcome::Rejected:
        appendEscaped(html, answer.c_str());  // the server's own message
        break;
      case Outcome::Declined:
        appendEscaped(html, I18N.get(StrId::STR_ONLINE_CLAUDE_DECLINED));
        break;
      case Outcome::CutShort:
        appendEscaped(html, I18N.get(StrId::STR_ONLINE_CLAUDE_CUT_SHORT));
        break;
      case Outcome::Failed:
      default:
        break;  // html stays empty: the caller reports a connection failure
    }
    return false;
  }
  headword = title;
  appendEscapedLines(html, answer);
  html += "<br><i>";
  html += I18N.get(StrId::STR_ONLINE_CLAUDE);
  html += "</i>";
  summary.clear();
  appendSummary(summary, answer);
  return true;
}

bool OnlineLookupActivity::fetchWiktionary(freeink::SecureHttpClient& session, const std::string& title,
                                           std::string& headword, std::string& html, std::string& summary) {
  String body;
  formOf.clear();
  lastStatus = get(session, restUrl(WIKTIONARY, "definition", title), body, WIKTIONARY_MAX_RESPONSE);
  if (lastStatus != 200) return false;

  // Keep only the English senses' text; the rest of the page (other languages,
  // parsed examples) would cost several times the heap.
  JsonDocument filter;
  filter["en"][0]["partOfSpeech"] = true;
  filter["en"][0]["definitions"][0]["definition"] = true;
  filter["en"][0]["definitions"][0]["examples"][0] = true;
  JsonDocument doc;
  const DeserializationError err =
      deserializeJson(doc, body.begin(), body.length(), DeserializationOption::Filter(filter));
  if (err) {
    LOG_ERR("ONLN", "Wiktionary JSON: %s", err.c_str());
    return false;
  }
  const JsonArrayConst entries = doc["en"].as<JsonArrayConst>();
  if (entries.isNull()) return false;

  html.clear();
  summary.clear();
  size_t totalSenses = 0;
  std::string firstSense;
  for (const JsonObjectConst entry : entries) {
    const char* pos = entry["partOfSpeech"] | "";
    const JsonArrayConst definitions = entry["definitions"].as<JsonArrayConst>();
    if (definitions.isNull()) continue;
    std::string list;
    size_t senses = 0;
    for (const JsonObjectConst d : definitions) {
      if (senses >= MAX_SENSES_PER_POS) break;
      const std::string definition = plainText(d["definition"] | "");
      if (definition.empty()) continue;
      ++senses;
      if (++totalSenses == 1) firstSense = definition;
      list += "<li>";
      appendEscaped(list, definition.c_str());
      if (const char* example = d["examples"][0].as<const char*>(); example && *example) {
        const std::string text = plainText(example);
        if (!text.empty()) {
          list += "<br><i>";
          appendEscaped(list, text.c_str());
          list += "</i>";
        }
      }
      list += "</li>";
      appendSummary(summary, senses == 1 && *pos ? std::string(pos) + ": " + definition : definition);
    }
    if (senses == 0) continue;
    if (!html.empty()) html += "<br>";
    html += "<i>";
    appendEscaped(html, pos);
    html += "</i><br><ol>";
    html += list;
    html += "</ol>";
  }
  if (html.empty()) return false;
  html += "<br><i>";
  html += WIKTIONARY;
  html += "</i>";
  headword = title;
  if (totalSenses == 1) formOf = formOfTarget(firstSense);
  return true;
}

bool OnlineLookupActivity::fetchWikipedia(freeink::SecureHttpClient& session, const std::string& title,
                                          std::string& headword, std::string& html, std::string& summary) {
  String body;
  lastStatus = get(session, restUrl(WIKIPEDIA, "summary", title), body, WIKIPEDIA_MAX_RESPONSE);
  if (lastStatus != 200) return false;

  JsonDocument filter;
  filter["title"] = true;
  filter["type"] = true;
  filter["description"] = true;
  filter["extract"] = true;
  JsonDocument doc;
  const DeserializationError err =
      deserializeJson(doc, body.begin(), body.length(), DeserializationOption::Filter(filter));
  if (err) {
    LOG_ERR("ONLN", "Wikipedia JSON: %s", err.c_str());
    return false;
  }
  // A disambiguation page's summary is just "X may refer to:".
  if (strcmp(doc["type"] | "", "disambiguation") == 0) {
    lastStatus = 404;
    return false;
  }
  const std::string extract = plainText(doc["extract"] | "");
  if (extract.empty()) return false;
  const char* description = doc["description"] | "";

  html.clear();
  if (*description) {
    html += "<i>";
    appendEscaped(html, description);
    html += "</i><br>";
  }
  appendEscaped(html, extract.c_str());
  html += "<br><i>";
  html += WIKIPEDIA;
  html += "</i>";
  summary.clear();
  appendSummary(summary, extract);
  headword = doc["title"] | title.c_str();
  return true;
}

bool OnlineLookupActivity::fetchExtract(freeink::SecureHttpClient& session, const char* site,
                                        const std::string& query, const bool intro, std::string& headword,
                                        std::string& html, std::string& summary) {
  String body;
  lastStatus = get(session, searchUrl(site, query, intro), body, EXTRACT_MAX_RESPONSE);
  if (lastStatus != 200) return false;

  JsonDocument filter;
  filter["query"]["pages"][0]["title"] = true;
  filter["query"]["pages"][0]["extract"] = true;
  JsonDocument doc;
  const DeserializationError err =
      deserializeJson(doc, body.begin(), body.length(), DeserializationOption::Filter(filter));
  if (err) {
    LOG_ERR("ONLN", "%s search JSON: %s", site, err.c_str());
    return false;
  }
  const JsonObjectConst page = doc["query"]["pages"][0].as<JsonObjectConst>();
  const char* extract = page["extract"] | "";
  if (!*extract) {
    lastStatus = 404;  // no hit
    return false;
  }
  html.clear();
  summary.clear();
  appendExtract(html, summary, extract);
  if (html.empty()) return false;
  html += "<br><i>";
  html += site;
  html += "</i>";
  headword = page["title"] | query.c_str();
  return true;
}

void OnlineLookupActivity::showResult(std::string headword, std::string html, Offer offer) {
  auto activity = makeUniqueNoThrow<DictionaryDefinitionActivity>(renderer, mappedInput, std::move(headword),
                                                                  std::move(html), true);
  if (!activity) {
    LOG_ERR("ONLN", "OOM: definition activity");
    fail(StrId::STR_DICT_LOW_MEMORY);
    return;
  }
  if (offer == Offer::Claude && !ClaudeLookup::configured()) offer = Offer::Nothing;
  if (offer == Offer::Claude) activity->offerClaude(StrId::STR_ONLINE_CLAUDE);
  if (offer == Offer::More) activity->offerClaude(StrId::STR_ONLINE_CLAUDE_MORE);
  {
    RenderLock lock;
    step = Step::Showing;
  }
  startActivityForResult(std::move(activity), [this, offer](const ActivityResult& result) {
    if (std::get_if<OnlineLookupResult>(&result.data)) {
      // The result screen is gone; show the status now, ask on the next loop.
      setStatus(StrId::STR_ONLINE_ASKING_CLAUDE);
      pending = offer == Offer::More ? Pending::Detailed : Pending::Meaning;
      return;
    }
    returnToReader();
  });
}

void OnlineLookupActivity::fail(const StrId reason) {
  {
    RenderLock lock;
    step = Step::Message;
    message = reason;
  }
  requestUpdate();
}

void OnlineLookupActivity::returnToReader() {
  {
    RenderLock lock;
    step = Step::Returning;
    status = StrId::STR_ONLINE_RETURNING;
  }
  requestUpdateAndWait();  // the silent restart that follows paints nothing until the book is back
  activityManager.goToReader(epubPath);
}

void OnlineLookupActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  GUI.drawHeader(renderer, Rect{safe.x, safe.y + metrics.topPadding, safe.width, metrics.headerHeight},
                 tr(STR_ONLINE_LOOKUP));

  // The looked-up text in the reader font, like the vocabulary screens; two
  // passes inside a prewarm scope so SD-card font glyphs load in one batch.
  const int fontId = SETTINGS.getReaderFontId();
  const int x = safe.x + metrics.contentSidePadding;
  const int width = safe.width - 2 * metrics.contentSidePadding;
  const int y = safe.y + metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const auto drawBody = [&] {
    const std::string title = renderer.truncatedText(fontId, text.c_str(), width, EpdFontFamily::BOLD);
    renderer.drawText(fontId, x, y, title.c_str(), true, EpdFontFamily::BOLD);
    if (step == Step::Message) {
      const int lineHeight = renderer.getLineHeight(fontId);
      const std::string line = renderer.truncatedText(fontId, I18N.get(message), width);
      renderer.drawText(fontId, x, y + lineHeight + lineHeight / 2, line.c_str());
    }
  };
  auto scope = renderer.getFontCacheManager()->createPrewarmScope();
  drawBody();
  scope.endScanAndPrewarm();
  drawBody();

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  if (step != Step::Message) {
    GUI.drawPopup(renderer, I18N.get(status));  // connecting, searching, returning
    return;
  }
  renderer.displayBuffer();
}
