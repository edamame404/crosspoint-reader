#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Spaced-repetition review of the words saved in /dictionaries/vocabulary.tsv (see
// VocabularyLog). One card per dictionary headword; the scheduling state is an
// append-only log in /.crosspoint/vocabulary-review.tsv, one line per rating,
// where the last line for a word wins. Days are local calendar days since
// 1970-01-01, so the reader's clock must have been set (any Wi-Fi join does it).
namespace VocabularyReview {

struct Card {
  uint32_t key;        // hash of the lowercased headword
  uint32_t offset;     // byte offset of the word's first line in /dictionaries/vocabulary.tsv
  bool isNew;
  uint32_t defOffset;  // offset of the word's last line with a definition (Claude's answer), or 0
};

struct Entry {
  std::string word;
  std::string headword;
  std::string book;
  std::string sentence;
  std::string definition;  // Claude's answer (older rows: a web digest); empty for a card-dictionary hit
};

struct Session {
  std::vector<Card> cards;  // due cards and new ones, in random order
  int dueCount = 0;
  int newCount = 0;
  int totalWords = 0;
  int daysUntilNext = -1;  // when nothing is due: days until the next review, -1 if none
};

enum class Result : uint8_t { Ok, NoClock, ReadError, LowMemory };
enum class Rating : uint8_t { Again, Good };

// Today's local day number, or -1 while the clock is unset.
int32_t today();

// Scans the word list and the review log. An empty session is Ok.
Result buildSession(int32_t day, Session& out);

// Reads the vocabulary.tsv line at `offset`.
bool readEntry(uint32_t offset, Entry& out);

// Every saved word in file order (oldest first), one card per headword.
Result listWords(std::vector<Card>& out);

// Drops every line of the word from vocabulary.tsv: the lines whose headword
// (else word) is the card's, so a hash collision cannot take another word
// with it. The review log keeps its schedule, so a later lookup of the same
// word resumes where it left off.
bool remove(uint32_t key, const std::string& word, const std::string& headword);

// After remove() every later line has moved: reads the file again and
// points the remaining cards at their lines. Cards whose word is gone are
// dropped.
Result refreshOffsets(std::vector<Card>& cards);

// Schedules the card and appends the rating to the review log. Returns true
// when the card should come back later in this session (Again).
bool rate(uint32_t key, Rating rating, int32_t day);

// Frees the in-memory review state once the screen closes.
void release();

}  // namespace VocabularyReview
