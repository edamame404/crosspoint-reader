#include "VocabularyWordsActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <Memory.h>

#include <algorithm>
#include <cstdio>

#include "VocabularyReviewActivity.h"
#include "components/UITheme.h"

namespace fui = freeink::ui;

void VocabularyWordsActivity::onEnter() {
  // Load before the base class asks for the first paint.
  loadResult = VocabularyReview::listWords(cards);
  std::reverse(cards.begin(), cards.end());
  UiListActivity::onEnter();
  nav.selected = 0;
}

// The card may have removed its word: read the list again and keep the
// selection in range.
void VocabularyWordsActivity::reload() {
  std::vector<VocabularyReview::Card> next;
  const auto result = VocabularyReview::listWords(next);
  std::reverse(next.begin(), next.end());
  RenderLock lock;
  loadResult = result;
  cards = std::move(next);
  windowStart = -1;  // rows moved: rebuild the window
  if (nav.selected >= listCount()) moveSelectionTo(std::max(0, listCount() - 1));
  requestUpdate();
}

// Materialize the row window starting at `start` (clamped). Each row is a
// seek into the vocabulary file, so this runs only when the viewport leaves
// the current window.
void VocabularyWordsActivity::refreshWindow(const int start) {
  const int total = listCount();
  int clamped = std::min(start, total - WINDOW);
  if (clamped < 0) clamped = 0;
  if (clamped == windowStart) return;

  windowCount = std::min(total - clamped, WINDOW);
  VocabularyReview::Entry entry;
  for (int i = 0; i < windowCount; i++) {
    if (VocabularyReview::readEntry(cards[clamped + i].offset, entry)) {
      windowLabels[i] = entry.headword.empty() ? entry.word : entry.headword;
      windowSubtitles[i] = entry.book;
    } else {
      windowLabels[i] = "?";
      windowSubtitles[i].clear();
    }
    fui::ListItem item;
    item.label = windowLabels[i].c_str();
    if (!windowSubtitles[i].empty()) item.subtitle = windowSubtitles[i].c_str();
    item.actionValue = static_cast<int16_t>(clamped + i);
    windowItems[i] = item;
  }
  windowStart = clamped;
}

void VocabularyWordsActivity::activateIndex(const int index) {
  if (index < 0 || index >= listCount()) return;
  app.clearTapFlash();
  nav.selected = index;
  auto card = makeUniqueNoThrow<VocabularyReviewActivity>(renderer, mappedInput, cards[index]);
  if (!card) return;
  startActivityForResult(std::move(card), [this](const ActivityResult&) { reload(); });
}

bool VocabularyWordsActivity::handleButtons() {
  using Button = MappedInputManager::Button;
  if (mappedInput.wasReleased(Button::Back)) {
    finish();
    return true;
  }
  if (mappedInput.wasReleased(Button::Confirm)) {
    activateIndex(nav.selected);
    return true;
  }
  return false;
}

void VocabularyWordsActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  screen.setContentMarginFromScreen(fui::Insets{
      static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
      static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
      static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height)), static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  if (loadResult != VocabularyReview::Result::Ok) {
    screen.centeredText(
        loadResult == VocabularyReview::Result::LowMemory ? tr(STR_DICT_LOW_MEMORY) : tr(STR_DICT_READ_FAILED),
        screen.theme().bodyText);
    return;
  }
  if (listCount() == 0) {
    screen.centeredText(tr(STR_VOCAB_EMPTY), screen.theme().bodyText);
    return;
  }

  fui::ListProps props;
  props.count = static_cast<uint16_t>(listCount());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  syncListViewport(screen, props);
  refreshWindow(nav.top);
  props.items = windowItems;
  props.itemsWindowFirst = static_cast<uint16_t>(windowStart);
  screen.list(props);
}

void VocabularyWordsActivity::drawChrome() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  char counter[24] = {};
  snprintf(counter, sizeof(counter), tr(STR_VOCAB_WORD_COUNT), listCount());
  GUI.drawHeader(renderer, Rect{safe.x, safe.y + metrics.topPadding, safe.width, metrics.headerHeight},
                 tr(STR_VOCABULARY), counter);
}

void VocabularyWordsActivity::drawFooter() {
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), listCount() > 0 ? tr(STR_OPEN) : "", tr(STR_DIR_UP),
                                            tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}
