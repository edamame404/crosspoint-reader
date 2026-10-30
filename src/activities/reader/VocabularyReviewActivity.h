#pragma once

#include <EpdFontFamily.h>
#include <I18n.h>

#include <string>

#include "activities/Activity.h"
#include "util/Dictionary.h"
#include "util/VocabularyReview.h"

// Flashcard review of the words saved from dictionary lookups. The front shows
// the word with the sentence it was found in; Show opens the dictionary entry
// (DictionaryDefinitionActivity) as the back; then Again or Good schedules the
// next review. Scheduling and storage live in VocabularyReview.
//
// Given one card it browses instead: the same front (Show, Remove) for that
// word only, no rating, and it closes once the word is removed.
class VocabularyReviewActivity final : public Activity {
 public:
  explicit VocabularyReviewActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("VocabularyReview", renderer, mappedInput) {}
  VocabularyReviewActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, VocabularyReview::Card card)
      : Activity("VocabularyReview", renderer, mappedInput), browsing(true), browseCard(card) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class Screen : uint8_t { Loading, Overview, Front, Rate, ConfirmRemove, Done, Message };

  struct BodyArea {
    int x;
    int y;
    int width;
    int height;
  };
  BodyArea bodyArea() const;

  void load();
  void showCard();
  void showDefinition();
  void rate(VocabularyReview::Rating rating);
  void askRemove();
  void removeCurrent();
  void openWords();
  // Word-wraps `text` at spaces from (x, y); stops before maxY. Words equal to
  // `emphasis` (ignoring case and edge punctuation) are drawn bold. Returns the
  // y below the last line drawn.
  int drawWrapped(int fontId, const char* text, int x, int y, int width, int maxY, EpdFontFamily::Style style,
                  const std::string& emphasis = {}) const;
  // Everything between the header and the button hints, in the reader font.
  // Runs twice per render: a prewarm scan, then the real draw.
  void drawBody(int textFontId, int wordFontId) const;

  Screen screen = Screen::Loading;
  const bool browsing = false;  // one card from the word list, no rating
  const VocabularyReview::Card browseCard{};
  bool busy = false;  // lookup popup over the current card
  StrId busyMessage = StrId::STR_DICT_LOOKING_UP;
  StrId message = StrId::STR_DICT_ERROR;
  VocabularyReview::Session session;
  VocabularyReview::Entry entry;
  size_t index = 0;
  int reviewed = 0;
  int32_t day = -1;
  bool noDefinition = false;
  Screen beforeRemove = Screen::Front;  // where Cancel on the remove question goes
  int wordFontId = 0;  // larger size of the reader font for the card's word; 0 = reader size

  Dictionary dict;
  bool dictOpenAttempted = false;
  bool dictOpenOk = false;
};
