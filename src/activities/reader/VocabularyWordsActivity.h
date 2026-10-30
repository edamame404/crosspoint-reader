#pragma once

#include <string>
#include <vector>

#include "activities/UiListActivity.h"
#include "util/VocabularyReview.h"

// Every saved word, newest first. Confirm opens the word's card (sentence,
// book, meaning, remove); the list reloads when the card closes.
class VocabularyWordsActivity final : public UiListActivity {
 public:
  VocabularyWordsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : UiListActivity("VocabularyWords", renderer, mappedInput) {}

  void onEnter() override;

 private:
  static constexpr int WINDOW = 16;

  int listCount() const override { return static_cast<int>(cards.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  bool handleButtons() override;
  void drawChrome() override;
  void drawFooter() override;
  void refreshWindow(int start);
  void reload();

  std::vector<VocabularyReview::Card> cards;  // newest first
  VocabularyReview::Result loadResult = VocabularyReview::Result::Ok;
  std::string windowLabels[WINDOW];
  std::string windowSubtitles[WINDOW];
  freeink::ui::ListItem windowItems[WINDOW];
  int windowStart = -1;
  int windowCount = 0;
};
