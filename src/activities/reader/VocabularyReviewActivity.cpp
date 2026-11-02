#include "VocabularyReviewActivity.h"

#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <Memory.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdio>

#include "CrossPointSettings.h"
#include "DictionaryDefinitionActivity.h"
#include "VocabularyWordsActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {

// The card's word is drawn this much larger than the reading size (the nearest
// installed size of an SD font family; the reading size when none is larger).
constexpr float WORD_SCALE = 1.4f;

void indexBuildYield(void*) { vTaskDelay(1); }

char asciiLower(const char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

bool isAsciiAlnum(const unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

// The token without edge punctuation: ASCII marks and U+2000..U+206F (curly
// quotes, dashes, ellipsis), compared to the emphasised word ignoring case.
bool tokenMatches(const char* token, size_t len, const std::string& word) {
  size_t start = 0;
  size_t end = len;
  while (start < end) {
    const auto c = static_cast<unsigned char>(token[start]);
    if (c < 0x80 && !isAsciiAlnum(c)) {
      ++start;
    } else if (c == 0xE2 && start + 2 < end && static_cast<unsigned char>(token[start + 1]) == 0x80) {
      start += 3;
    } else {
      break;
    }
  }
  while (end > start) {
    const auto c = static_cast<unsigned char>(token[end - 1]);
    if (c < 0x80 && !isAsciiAlnum(c)) {
      --end;
    } else if (end >= start + 3 && static_cast<unsigned char>(token[end - 3]) == 0xE2 &&
               static_cast<unsigned char>(token[end - 2]) == 0x80) {
      end -= 3;
    } else {
      break;
    }
  }
  if (end - start != word.size()) return false;
  for (size_t i = 0; i < word.size(); ++i) {
    if (asciiLower(token[start + i]) != asciiLower(word[i])) return false;
  }
  return true;
}

}  // namespace

void VocabularyReviewActivity::onEnter() {
  Activity::onEnter();
  screen = Screen::Loading;
  busyMessage = StrId::STR_LOADING_POPUP;
  requestUpdate();
}

void VocabularyReviewActivity::onExit() {
  VocabularyReview::release();
  Activity::onExit();
}

void VocabularyReviewActivity::load() {
  requestUpdateAndWait();  // paint the loading popup before reading the SD card
  if (browsing) {
    const int variant = renderer.resolveFontVariant(SETTINGS.getReaderFontId(), WORD_SCALE);
    {
      RenderLock lock;
      wordFontId = variant;
      session.cards.assign(1, browseCard);
      session.totalWords = 1;
      index = 0;
    }
    showCard();
    return;
  }
  day = VocabularyReview::today();
  VocabularyReview::Session next;
  const auto result = VocabularyReview::buildSession(day, next);
  // After the session is built: a font variant needs a sizeable free block.
  const int variant = renderer.resolveFontVariant(SETTINGS.getReaderFontId(), WORD_SCALE);
  RenderLock lock;
  wordFontId = variant;
  switch (result) {
    case VocabularyReview::Result::Ok:
      session = std::move(next);
      screen = Screen::Overview;
      break;
    case VocabularyReview::Result::NoClock:
      message = StrId::STR_VOCAB_NO_CLOCK;
      screen = Screen::Message;
      break;
    case VocabularyReview::Result::LowMemory:
      message = StrId::STR_DICT_LOW_MEMORY;
      screen = Screen::Message;
      break;
    case VocabularyReview::Result::ReadError:
    default:
      message = StrId::STR_DICT_READ_FAILED;
      screen = Screen::Message;
      break;
  }
  requestUpdate();
}

void VocabularyReviewActivity::showCard() {
  // Read outside the lock, then swap in: render() draws `entry` on its own task.
  size_t next = index;
  VocabularyReview::Entry nextEntry;
  while (next < session.cards.size() && !VocabularyReview::readEntry(session.cards[next].offset, nextEntry)) {
    ++next;  // an unreadable line (file edited on a computer) is skipped
  }
  if (browsing && next >= session.cards.size()) {
    finish();  // the browsed word was removed (or its line is unreadable)
    return;
  }
  RenderLock lock;
  index = next;
  entry = std::move(nextEntry);
  noDefinition = false;
  screen = index < session.cards.size() ? Screen::Front : Screen::Done;
  requestUpdate();
}

void VocabularyReviewActivity::showDefinition() {
  std::string definition;
  std::string headword;
  const std::string& query = entry.headword.empty() ? entry.word : entry.headword;
  // Claude's answer for the word in its sentence comes first: the latest row
  // of the word that carries one. The card dictionary covers the rest, and is
  // opened (with its busy popup, one more refresh) only then.
  std::string logged = entry.definition;
  const uint32_t defOffset = session.cards[index].defOffset;
  if (defOffset != 0 && defOffset != session.cards[index].offset) {
    VocabularyReview::Entry latest;
    if (VocabularyReview::readEntry(defOffset, latest) && !latest.definition.empty()) logged = std::move(latest.definition);
  }
  std::unique_ptr<DictionaryDefinitionActivity> activity;
  if (!logged.empty()) {
    activity = makeUniqueNoThrow<DictionaryDefinitionActivity>(renderer, mappedInput, std::string(query), logged, false);
  } else {
    {
      RenderLock lock;
      busy = true;
      busyMessage = StrId::STR_DICT_LOOKING_UP;
    }
    if (!dictOpenAttempted) {
      dictOpenAttempted = true;
      dictOpenOk = SETTINGS.dictionaryName[0] != '\0' && dict.open(SETTINGS.dictionaryName);
      if (dictOpenOk && dict.needsIndex()) {
        {
          RenderLock lock;
          busyMessage = StrId::STR_DICT_INDEXING;
        }
        requestUpdateAndWait();
        dictOpenOk = dict.buildIndex(&indexBuildYield);
      }
    }
    requestUpdateAndWait();
    Dictionary::LookupResult result = Dictionary::LookupResult::NotFound;
    DictLocation location;
    if (dictOpenOk && dict.lookup(query.c_str(), definition, headword, &result, &location)) {
      activity = makeUniqueNoThrow<DictionaryDefinitionActivity>(renderer, mappedInput, std::move(headword),
                                                                 std::move(definition), dict.definitionsAreHtml());
    }
  }
  {
    RenderLock lock;
    busy = false;
    if (!activity) {
      noDefinition = true;
      screen = Screen::Rate;
    }
  }
  if (!activity) {
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(activity), [this](const ActivityResult&) {
    RenderLock lock;
    screen = browsing ? Screen::Front : Screen::Rate;
    requestUpdate();
  });
}

void VocabularyReviewActivity::rate(const VocabularyReview::Rating rating) {
  const VocabularyReview::Card card = session.cards[index];
  const bool again = VocabularyReview::rate(card.key, rating, day);
  {
    RenderLock lock;
    if (again) session.cards.push_back(VocabularyReview::Card{card.key, card.offset, false, card.defOffset});  // again, at the end
    ++reviewed;
    ++index;
  }
  showCard();
}

void VocabularyReviewActivity::askRemove() {
  RenderLock lock;
  beforeRemove = screen;
  screen = Screen::ConfirmRemove;
  requestUpdate();
}

void VocabularyReviewActivity::removeCurrent() {
  const uint32_t key = session.cards[index].key;
  {
    RenderLock lock;
    busy = true;
    busyMessage = StrId::STR_VOCAB_REMOVING;
  }
  requestUpdateAndWait();
  bool ok = VocabularyReview::remove(key, entry.word, entry.headword);
  {
    RenderLock lock;
    busy = false;
    if (ok) {
      // Every copy of the card goes, including an Again re-queue; the ones
      // before the current position shift the index.
      auto& cards = session.cards;
      size_t before = 0;
      for (size_t i = 0; i < index && i < cards.size(); ++i) {
        if (cards[i].key == key) ++before;
      }
      cards.erase(std::remove_if(cards.begin(), cards.end(),
                                 [key](const VocabularyReview::Card& c) { return c.key == key; }),
                  cards.end());
      index -= before;
      if (session.totalWords > 0) --session.totalWords;
      // The rewrite moved every later line: point the remaining cards at them again.
      if (VocabularyReview::refreshOffsets(cards) != VocabularyReview::Result::Ok) {
        ok = false;
        message = StrId::STR_DICT_READ_FAILED;
        screen = Screen::Message;
      }
    } else {
      message = StrId::STR_VOCAB_REMOVE_FAILED;
      screen = Screen::Message;
    }
  }
  if (ok) {
    showCard();
  } else {
    requestUpdate();
  }
}

void VocabularyReviewActivity::openWords() {
  auto activity = makeUniqueNoThrow<VocabularyWordsActivity>(renderer, mappedInput);
  if (!activity) return;
  startActivityForResult(std::move(activity), [this](const ActivityResult&) {
    // Words may have been removed: rebuild the session.
    RenderLock lock;
    screen = Screen::Loading;
    busyMessage = StrId::STR_LOADING_POPUP;
    requestUpdate();
  });
}

void VocabularyReviewActivity::loop() {
  if (screen == Screen::Loading) {
    load();
    return;
  }
  if (busy) return;

  using Button = MappedInputManager::Button;
  const bool back = mappedInput.wasReleased(Button::Back);
  const bool confirm = mappedInput.wasReleased(Button::Confirm);
  const bool previous = mappedInput.wasReleased(Button::NavPrevious);
  const bool next = mappedInput.wasReleased(Button::NavNext);
  switch (screen) {
    case Screen::Overview:
      if (back) {
        finish();
      } else if (confirm && !session.cards.empty()) {
        index = 0;
        showCard();
      } else if (next && session.totalWords > 0) {
        openWords();
      }
      break;
    case Screen::Front:
      // Good without Show: the word was known on sight.
      if (back) {
        finish();
      } else if (confirm) {
        showDefinition();
      } else if (previous && !browsing) {
        rate(VocabularyReview::Rating::Good);
      } else if (next) {
        askRemove();
      }
      break;
    case Screen::Rate:
      // Back returns to the front of the same card, where Show reopens the meaning.
      if (back) {
        RenderLock lock;
        screen = Screen::Front;
        requestUpdate();
      } else if (previous && !browsing) {
        rate(VocabularyReview::Rating::Good);  // same button as on the front
      } else if (confirm && !browsing) {
        rate(VocabularyReview::Rating::Again);  // the usual answer once the meaning had to be shown
      } else if (next) {
        askRemove();
      }
      break;
    case Screen::ConfirmRemove:
      if (back) {
        RenderLock lock;
        screen = beforeRemove;
        requestUpdate();
      } else if (confirm) {
        removeCurrent();
      }
      break;
    case Screen::Done:
    case Screen::Message:
      if (back || confirm) finish();
      break;
    case Screen::Loading:
      break;
  }
}

VocabularyReviewActivity::BodyArea VocabularyReviewActivity::bodyArea() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto orientation = renderer.getOrientation();
  const bool isInverted = orientation == GfxRenderer::Orientation::PortraitInverted;
  const int hintGutterWidth = (orientation == GfxRenderer::Orientation::LandscapeClockwise ||
                               orientation == GfxRenderer::Orientation::LandscapeCounterClockwise)
                                  ? metrics.sideButtonHintsWidth
                                  : 0;
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int contentLeft =
      std::max(left, orientation == GfxRenderer::Orientation::LandscapeClockwise ? hintGutterWidth : 0);
  const int contentRight =
      std::max(right, orientation == GfxRenderer::Orientation::LandscapeCounterClockwise ? hintGutterWidth : 0);
  const int x = contentLeft + metrics.contentSidePadding;
  const int y = std::max(top, isInverted ? metrics.buttonHintsHeight : 0) + metrics.topPadding + metrics.headerHeight +
                metrics.verticalSpacing;
  const int bottomArea = std::max(bottom, metrics.buttonHintsHeight) + metrics.verticalSpacing;
  return {x, y, renderer.getScreenWidth() - contentLeft - contentRight - 2 * metrics.contentSidePadding,
          renderer.getScreenHeight() - y - bottomArea};
}

int VocabularyReviewActivity::drawWrapped(const int fontId, const char* text, const int x, int y, const int width,
                                          const int maxY, const EpdFontFamily::Style style,
                                          const std::string& emphasis) const {
  const int lineHeight = renderer.getLineHeight(fontId);
  const int space = renderer.getSpaceWidth(fontId, style);
  std::string token;
  int lineX = 0;
  bool lineUsed = false;
  const char* p = text;
  while (*p) {
    while (*p == ' ') ++p;
    if (!*p) break;
    const char* end = p;
    while (*end && *end != ' ') ++end;
    token.assign(p, static_cast<size_t>(end - p));
    p = end;

    const EpdFontFamily::Style tokenStyle =
        !emphasis.empty() && tokenMatches(token.data(), token.size(), emphasis) ? EpdFontFamily::BOLD : style;
    int w = renderer.getTextWidth(fontId, token.c_str(), tokenStyle);
    if (lineUsed && lineX + space + w > width) {
      y += lineHeight;
      lineX = 0;
      lineUsed = false;
    }
    if (y + lineHeight > maxY) return y;
    if (w > width) {
      token = renderer.truncatedText(fontId, token.c_str(), width, tokenStyle);
      w = width;
    }
    if (lineUsed) lineX += space;
    renderer.drawText(fontId, x + lineX, y, token.c_str(), true, tokenStyle);
    lineX += w;
    lineUsed = true;
  }
  return lineUsed ? y + lineHeight : y;
}

void VocabularyReviewActivity::drawBody(const int textFontId, const int wordFontId) const {
  const BodyArea body = bodyArea();
  const int maxY = body.y + body.height;
  const int gap = renderer.getLineHeight(textFontId) / 2;
  int y = body.y;
  char line[96];

  switch (screen) {
    case Screen::Overview:
      if (session.cards.empty()) {
        y = drawWrapped(textFontId, session.totalWords == 0 ? tr(STR_VOCAB_EMPTY) : tr(STR_VOCAB_NOTHING_DUE), body.x,
                        y, body.width, maxY, EpdFontFamily::BOLD);
        if (session.daysUntilNext == 1) {
          y = drawWrapped(textFontId, tr(STR_VOCAB_NEXT_TOMORROW), body.x, y + gap, body.width, maxY,
                          EpdFontFamily::REGULAR);
        } else if (session.daysUntilNext > 1) {
          snprintf(line, sizeof(line), tr(STR_VOCAB_NEXT_IN_DAYS), session.daysUntilNext);
          y = drawWrapped(textFontId, line, body.x, y + gap, body.width, maxY, EpdFontFamily::REGULAR);
        }
      } else {
        snprintf(line, sizeof(line), tr(STR_VOCAB_TO_REVIEW), session.dueCount, session.newCount);
        y = drawWrapped(textFontId, line, body.x, y, body.width, maxY, EpdFontFamily::BOLD);
      }
      if (session.totalWords > 0) {
        snprintf(line, sizeof(line), tr(STR_VOCAB_SAVED), session.totalWords);
        drawWrapped(textFontId, line, body.x, y + gap, body.width, maxY, EpdFontFamily::REGULAR);
      }
      break;
    case Screen::Front:
    case Screen::Rate:
    case Screen::ConfirmRemove: {
      const std::string& word = entry.headword.empty() ? entry.word : entry.headword;
      y = drawWrapped(wordFontId, word.c_str(), body.x, y, body.width, maxY, EpdFontFamily::BOLD);
      // Keep room under the sentence for the book title and the rating prompt.
      const int reserve = 4 * renderer.getLineHeight(textFontId);
      if (!entry.sentence.empty()) {
        y = drawWrapped(textFontId, entry.sentence.c_str(), body.x, y + gap, body.width, maxY - reserve,
                        EpdFontFamily::REGULAR, entry.word);
      }
      if (!entry.book.empty()) {
        const std::string book =
            renderer.truncatedText(textFontId, entry.book.c_str(), body.width, EpdFontFamily::ITALIC);
        renderer.drawText(textFontId, body.x, y + gap, book.c_str(), true, EpdFontFamily::ITALIC);
        y += gap + renderer.getLineHeight(textFontId);
      }
      if (screen == Screen::Rate) {
        // A word with no meaning to show still gets rated; the miss sits above the question.
        if (noDefinition) {
          y = drawWrapped(textFontId, tr(STR_DICT_NOT_IN_DICTIONARY), body.x, y + 2 * gap, body.width, maxY,
                          EpdFontFamily::REGULAR) - gap;
        }
        drawWrapped(textFontId, tr(STR_VOCAB_KNEW_IT), body.x, y + 2 * gap, body.width, maxY, EpdFontFamily::BOLD);
      }
      break;
    }
    case Screen::Done:
      y = drawWrapped(textFontId, tr(STR_VOCAB_DONE), body.x, y, body.width, maxY, EpdFontFamily::BOLD);
      snprintf(line, sizeof(line), tr(STR_VOCAB_REVIEWED), reviewed);
      drawWrapped(textFontId, line, body.x, y + gap, body.width, maxY, EpdFontFamily::REGULAR);
      break;
    case Screen::Message:
      drawWrapped(textFontId, I18N.get(message), body.x, y, body.width, maxY, EpdFontFamily::BOLD);
      break;
    case Screen::Loading:
      break;
  }
}

void VocabularyReviewActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto orientation = renderer.getOrientation();
  const bool isLandscapeCw = orientation == GfxRenderer::Orientation::LandscapeClockwise;
  const bool isLandscapeCcw = orientation == GfxRenderer::Orientation::LandscapeCounterClockwise;
  const int hintGutterWidth = (isLandscapeCw || isLandscapeCcw) ? metrics.sideButtonHintsWidth : 0;
  const int contentX = isLandscapeCw ? hintGutterWidth : 0;
  const int contentWidth = renderer.getScreenWidth() - hintGutterWidth;
  const int contentY = orientation == GfxRenderer::Orientation::PortraitInverted ? metrics.buttonHintsHeight : 0;

  const bool onCard = screen == Screen::Front || screen == Screen::Rate || screen == Screen::ConfirmRemove;
  char counter[16] = {};
  if (onCard && !browsing) {
    snprintf(counter, sizeof(counter), "%u/%u", static_cast<unsigned>(index + 1),
             static_cast<unsigned>(session.cards.size()));
  }
  GUI.drawHeader(renderer, Rect{contentX, contentY + metrics.topPadding, contentWidth, metrics.headerHeight},
                 tr(STR_VOCABULARY), counter[0] ? counter : nullptr);

  // Same reader font as the dictionary entry. Two-pass draw inside a prewarm
  // scope so SD-card font glyphs load in one batch.
  const int textFontId = SETTINGS.getReaderFontId();
  const int cardWordFontId = wordFontId != 0 && renderer.ensureFontLoaded(wordFontId) ? wordFontId : textFontId;
  auto scope = renderer.getFontCacheManager()->createPrewarmScope();
  drawBody(textFontId, cardWordFontId);  // scan pass: records codepoints only
  scope.endScanAndPrewarm();
  drawBody(textFontId, cardWordFontId);

  const char* backLabel = tr(STR_BACK);
  const char* confirmLabel = "";
  const char* previousLabel = "";
  const char* nextLabel = "";
  switch (screen) {
    case Screen::Overview:
      if (!session.cards.empty()) confirmLabel = tr(STR_VOCAB_START);
      if (session.totalWords > 0) nextLabel = tr(STR_VOCAB_WORDS);
      break;
    case Screen::Front:
      confirmLabel = tr(STR_VOCAB_SHOW);
      if (!browsing) previousLabel = tr(STR_VOCAB_GOOD);
      nextLabel = tr(STR_VOCAB_REMOVE);
      break;
    case Screen::Rate:
      if (!browsing) {
        confirmLabel = tr(STR_VOCAB_AGAIN);
        previousLabel = tr(STR_VOCAB_GOOD);
      }
      nextLabel = tr(STR_VOCAB_REMOVE);
      break;
    case Screen::ConfirmRemove:
      backLabel = tr(STR_CANCEL);
      confirmLabel = tr(STR_VOCAB_REMOVE);
      break;
    default:
      break;
  }
  const auto labels = mappedInput.mapLabels(backLabel, confirmLabel, previousLabel, nextLabel);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  if (busy || screen == Screen::Loading) {
    GUI.drawPopup(renderer, I18N.get(busyMessage));
    return;
  }
  if (screen == Screen::ConfirmRemove) {
    GUI.drawPopup(renderer, tr(STR_VOCAB_REMOVE_CONFIRM));
    return;
  }
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}
