#pragma once

#include <string>

// Appends every successful dictionary lookup to /dictionaries/vocabulary.tsv on the SD card,
// one tab-separated record per line: time, word, headword, book, sentence,
// definition. A computer-side script turns the file into flashcards. The
// definition is only filled for online lookups: for the others it already
// lives in the dictionary on the card.
namespace VocabularyLog {

constexpr const char* PATH = "/dictionaries/vocabulary.tsv";
// Rewrites (VocabularyReview::remove) go through this file and a rename.
constexpr const char* TMP_PATH = "/.crosspoint/vocabulary.tmp";

// A power cut between the remove and the rename of a rewrite leaves only the
// temp file, which is complete: moves it into place. Every reader of the
// file calls this first.
void recover();

// Book title recorded with the following lookups, including nested lookups
// made from inside a definition.
void setBook(const std::string& title);
const std::string& book();

// A repeat of the latest row (same text and sentence, no new definition) is
// not written again.
void append(const std::string& word, const std::string& headword, const std::string& sentence,
            const std::string& definition = {});

// The headword an earlier lookup of the same text was saved under, or "".
// A new lookup reuses it so the word keeps one card, whatever form the new
// answer names.
std::string headwordFor(const std::string& word);

}  // namespace VocabularyLog
