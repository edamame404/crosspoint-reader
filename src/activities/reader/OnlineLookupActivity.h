#pragma once

#include <I18n.h>

#include <string>

#include "activities/Activity.h"

// Asks Claude what a word or phrase means in the sentence it was read in
// (see util/ClaudeLookup.h), for words the card's dictionary lacks or whose
// senses do not fit. Runs in place of the reader, which releases the book
// first so WiFi and TLS have the heap they need, and returns to the book
// through a silent restart like KOReader sync does. The answer is logged to
// the vocabulary file under the dictionary form Claude names. The radio is
// off whenever an answer is on screen; More (the full explanation) joins the
// network again first.
class OnlineLookupActivity final : public Activity {
 public:
  OnlineLookupActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string epubPath, std::string text,
                       std::string sentence)
      : Activity("OnlineLookup", renderer, mappedInput),
        epubPath(std::move(epubPath)),
        text(std::move(text)),
        sentence(std::move(sentence)) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class Step : uint8_t { Connecting, Asking, Showing, Message, Returning };

  void onWifiSelectionComplete(bool success);
  void setStatus(StrId status);
  void radioOff();
  bool heapAllowsRequest() const;
  // One question. False with `html` holding a message to show instead of an
  // answer, or empty when the request never completed.
  bool askClaude(const std::string& title, bool detailed, std::string& headword, std::string& html,
                 std::string& summary);
  // The meaning (logged like any lookup) or, with `detailed`, the full
  // explanation (shown, not logged).
  void ask(bool detailed);
  void showResult(std::string headword, std::string html, bool offerMore);
  void fail(StrId message);
  void returnToReader();

  const std::string epubPath;
  const std::string text;
  std::string sentence;
  Step step = Step::Connecting;
  StrId status = StrId::STR_CONNECTING;
  StrId message = StrId::STR_CONNECTION_FAILED;
  enum class Pending : uint8_t { None, Meaning, Detailed };
  Pending pending = Pending::None;  // the question to send from loop(), once the network is up
  Pending lastAsked = Pending::Meaning;  // what Retry asks again
  bool abortedByUser = false;       // Back was held while a reply was awaited
};
