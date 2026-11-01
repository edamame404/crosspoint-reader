#pragma once

#include <string>

// Appends every successful dictionary lookup to /dictionaries/vocabulary.tsv on the SD card,
// one tab-separated record per line: time, word, headword, book, sentence,
// definition. A computer-side script turns the file into flashcards. The
// definition is only filled for online lookups: for the others it already
// lives in the dictionary on the card.
namespace VocabularyLog {

// Book title recorded with the following lookups, including nested lookups
// made from inside a definition.
void setBook(const std::string& title);
const std::string& book();

void append(const std::string& word, const std::string& headword, const std::string& sentence,
            const std::string& definition = {});

}  // namespace VocabularyLog
