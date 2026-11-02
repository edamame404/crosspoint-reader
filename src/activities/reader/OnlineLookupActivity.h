#pragma once

#include <I18n.h>

#include <string>

#include "activities/Activity.h"

namespace freeink {
class SecureHttpClient;
}

// Looks a word or phrase up beyond the card's dictionary. The web source asks
// Wiktionary, then Wikipedia: the entry page as selected and in lowercase, a
// form-of entry's base word, then each site's search (inflected or reworded
// phrases, pages too big for the entry endpoint). The Claude source asks
// Claude what the text means in its sentence (see util/ClaudeLookup.h).
// Runs in place of the reader, which releases the book first so WiFi and TLS
// have the heap they need, and returns to the book through a silent restart
// like KOReader sync does. A hit is logged to the vocabulary file with its
// definition, since the card cannot supply one. The radio is off whenever a
// result is on screen; a follow-up question (Claude, More) joins again first.
class OnlineLookupActivity final : public Activity {
 public:
  OnlineLookupActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string epubPath, std::string text,
                       std::string sentence, OnlineLookupResult::Source source = OnlineLookupResult::Source::Web)
      : Activity("OnlineLookup", renderer, mappedInput),
        epubPath(std::move(epubPath)),
        text(std::move(text)),
        sentence(std::move(sentence)),
        source(source) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class Step : uint8_t { Connecting, Searching, Showing, Message, Returning };

  void onWifiSelectionComplete(bool success);
  void setStatus(StrId status);
  void radioOff();
  void search();
  bool heapAllowsRequest() const;
  bool searchWeb(freeink::SecureHttpClient& session, const std::string& title, const std::string& lower,
                 std::string& headword, std::string& html, std::string& summary);
  // False with `html` holding a message to show instead of a definition, or
  // empty when the request never completed.
  bool askClaude(freeink::SecureHttpClient& session, const std::string& title, bool detailed, std::string& headword,
                 std::string& html, std::string& summary);
  // A Claude question asked from a result screen: the meaning (Claude on a
  // web result, logged like any lookup) or the full explanation (More on a
  // Claude answer, shown but not logged).
  void askFollowUp(bool detailed);
  bool fetchWiktionary(freeink::SecureHttpClient& session, const std::string& title, std::string& headword,
                       std::string& html, std::string& summary);
  bool fetchWikipedia(freeink::SecureHttpClient& session, const std::string& title, std::string& headword,
                      std::string& html, std::string& summary);
  // Best search hit for `query` on a MediaWiki site, as a plain-text extract.
  bool fetchExtract(freeink::SecureHttpClient& session, const char* site, const std::string& query, bool intro,
                    std::string& headword, std::string& html, std::string& summary);
  // What Confirm offers on the result screen.
  enum class Offer : uint8_t { Nothing, Claude, More };
  void showResult(std::string headword, std::string html, Offer offer);
  void fail(StrId message);
  void returnToReader();

  const std::string epubPath;
  const std::string text;
  std::string sentence;
  const OnlineLookupResult::Source source;
  Step step = Step::Connecting;
  StrId status = StrId::STR_CONNECTING;
  StrId message = StrId::STR_CONNECTION_FAILED;
  bool searchPending = false;
  enum class Pending : uint8_t { None, Meaning, Detailed };
  Pending pending = Pending::None;  // a follow-up chosen on a result screen, sent from loop()
  int lastStatus = 0;  // HTTP status of the last request; -1 when it never completed
  std::string formOf;  // base word when the last Wiktionary entry was only "plural of X" or similar
};
