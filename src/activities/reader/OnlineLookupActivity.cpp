#include "OnlineLookupActivity.h"

#include <EpdFontFamily.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <Logging.h>
#include <Memory.h>
#include <Utf8.h>
#include <WiFi.h>

#include <algorithm>
#include <cctype>

#include "CrossPointSettings.h"
#include "DictionaryDefinitionActivity.h"
#include "ReaderUtils.h"
#include "SilentRestart.h"
#include "activities/ActivityManager.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/UITheme.h"
#include "network/HttpDownloader.h"
#include "util/ClaudeLookup.h"
#include "util/Dictionary.h"
#include "util/VocabularyLog.h"

namespace {

constexpr size_t MAX_SUMMARY_BYTES = 900;  // fits one field of the vocabulary file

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

bool sameIgnoringCase(const std::string& a, const std::string& b) {
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(),
                    [](const unsigned char x, const unsigned char y) { return std::tolower(x) == std::tolower(y); });
}

// Plain-text digest for the vocabulary file, cut at a UTF-8 boundary.
void appendSummary(std::string& summary, const std::string& piece) {
  if (piece.empty() || summary.size() >= MAX_SUMMARY_BYTES) return;
  if (!summary.empty()) summary += "; ";
  const int room = static_cast<int>(std::min(piece.size(), MAX_SUMMARY_BYTES - summary.size()));
  summary.append(piece, 0, static_cast<size_t>(utf8SafeTruncateBuffer(piece.data(), room)));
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
  setStatus(StrId::STR_ONLINE_ASKING_CLAUDE);
  pending = Pending::Meaning;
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
  step = Step::Asking;
  status = next;
  requestUpdate();
}

void OnlineLookupActivity::loop() {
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
                               setStatus(wanted == Pending::Detailed ? StrId::STR_ONLINE_ASKING_MORE
                                                                     : StrId::STR_ONLINE_ASKING_CLAUDE);
                               pending = wanted;
                             });
      return;
    }
    lastAsked = wanted;
    ask(wanted == Pending::Detailed);
    return;
  }
  if (step == Step::Message) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      returnToReader();
    } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      // Retry: the same question again, joining the network first if it is down.
      setStatus(lastAsked == Pending::Detailed ? StrId::STR_ONLINE_ASKING_MORE : StrId::STR_ONLINE_ASKING_CLAUDE);
      pending = lastAsked;
    }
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

void OnlineLookupActivity::ask(const bool detailed) {
  if (!heapAllowsRequest()) {
    fail(StrId::STR_DICT_LOW_MEMORY);
    return;
  }
  const std::string title = Dictionary::trimWord(text.c_str());
  requestUpdateAndWait();  // paint the status popup before blocking on the network

  std::string headword;
  std::string html;
  std::string summary;
  abortedByUser = false;
  const bool found = askClaude(title, detailed, headword, html, summary);
  radioOff();  // the answer may sit on screen for minutes; More joins again
  if (abortedByUser) {
    returnToReader();
    return;
  }
  if (!found) {
    if (html.empty()) {
      fail(StrId::STR_CONNECTION_FAILED);
    } else {
      showResult(std::move(headword), std::move(html), false);  // the API's own message; nothing to log
    }
    return;
  }
  if (detailed) {
    showResult(std::move(headword), std::move(html), false);
    return;
  }
  // Logged under the dictionary form Claude named, with the text as read in
  // the book beside it; a later answer for the same word wins on the card.
  // Text looked up before keeps the headword it was saved under, so the word
  // does not get a second card when the new answer names another form.
  const std::string word = Dictionary::cleanWord(title.c_str());
  if (const std::string known = VocabularyLog::headwordFor(word); !known.empty()) headword = known;
  VocabularyLog::append(word, headword, sentence, summary);
  showResult(std::move(headword), std::move(html), true);
}

bool OnlineLookupActivity::askClaude(const std::string& title, const bool detailed, std::string& headword,
                                     std::string& html, std::string& summary) {
  using Outcome = ClaudeLookup::Outcome;
  std::string answer;
  // Back gives up on the reply. loop() is blocked by the request, so input is
  // sampled from the wait loop, as the web server does during an upload.
  const auto backPressed = [this] {
    mappedInput.update(true);
    if (gpio.rawInputActive()) {
      delay(6);
      mappedInput.update(true);
    }
    return mappedInput.isPressed(MappedInputManager::Button::Back) ||
           mappedInput.wasPressed(MappedInputManager::Button::Back);
  };
  const Outcome outcome =
      ClaudeLookup::ask(title, sentence, VocabularyLog::book(), detailed, headword, answer, backPressed);
  html.clear();
  if (outcome == Outcome::Aborted) {
    abortedByUser = true;
    return false;
  }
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
  if (headword.empty()) headword = title;
  // The book's own wording sits under the dictionary form when they differ
  // ("pulling my leg" under "pull someone's leg"); the status screen is gone.
  if (!sameIgnoringCase(Dictionary::cleanWord(title.c_str()), headword)) {
    html += "<i>";
    appendEscaped(html, title.c_str());
    html += "</i><br>";
  }
  appendEscapedLines(html, answer);
  html += "<br><i>";
  html += I18N.get(StrId::STR_ONLINE_CLAUDE);
  html += "</i>";
  summary.clear();
  appendSummary(summary, answer);
  return true;
}

void OnlineLookupActivity::showResult(std::string headword, std::string html, const bool offerMore) {
  auto activity = makeUniqueNoThrow<DictionaryDefinitionActivity>(renderer, mappedInput, std::move(headword),
                                                                  std::move(html), true);
  if (!activity) {
    LOG_ERR("ONLN", "OOM: definition activity");
    fail(StrId::STR_DICT_LOW_MEMORY);
    return;
  }
  if (offerMore) activity->offerClaude(StrId::STR_ONLINE_CLAUDE_MORE);
  {
    RenderLock lock;
    step = Step::Showing;
  }
  startActivityForResult(std::move(activity), [this](const ActivityResult& result) {
    if (std::get_if<OnlineLookupResult>(&result.data)) {
      // More: the answer screen is gone; show the status now, ask on the next loop.
      setStatus(StrId::STR_ONLINE_ASKING_MORE);
      pending = Pending::Detailed;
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

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), step == Step::Message ? tr(STR_RETRY) : "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  if (step != Step::Message) {
    GUI.drawPopup(renderer, I18N.get(status));  // connecting, asking, returning
    return;
  }
  renderer.displayBuffer();
}
