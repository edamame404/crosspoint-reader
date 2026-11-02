#pragma once

#include <cstdint>
#include <functional>
#include <string>

// Asks Claude what a word or phrase means in the sentence it was read in,
// through the Anthropic Messages API. Set up by /.crosspoint/claude.txt on the
// card: the API key on the first line and, optionally, a model id on the
// second (default claude-opus-5-5). Without the file the reader offers no
// Claude button. Each question is one request, billed to the key's account.
namespace ClaudeLookup {

// Whether the key file exists. A hit is remembered for the session; a miss is
// checked again, since File Transfer can add the file while the reader is on.
bool configured();

enum class Outcome : uint8_t {
  Answered,  // `answer` is Claude's plain-text reply
  NoKey,     // the key file is missing or empty
  Rejected,  // the server refused the request: `answer` is its message (bad key, no credit, unknown model)
  Declined,  // Claude would not answer this question
  CutShort,  // the reply budget ran out before any text was written
  Failed,    // the request never completed (no network, timeout, reply too big)
  Aborted,   // `shouldAbort` said to stop while the reply was awaited
};

// One question over its own TLS session, which is closed before the reply is
// parsed (the session's buffers and the parsed reply do not both fit the
// heap): the meaning in context, or with `detailed` a full explanation
// (senses, origin, usage, background). The meaning answer names the
// dictionary form of the word or phrase (the infinitive, the singular, the
// idiom as a dictionary lists it): it comes back in `headword`, with the IPA
// pronunciation left in the answer.
// `shouldAbort` (optional) is polled while the reply is awaited.
Outcome ask(const std::string& text, const std::string& sentence, const std::string& book, bool detailed,
            std::string& headword, std::string& answer, const std::function<bool()>& shouldAbort = nullptr);

}  // namespace ClaudeLookup
