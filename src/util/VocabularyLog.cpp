#include "VocabularyLog.h"

#include <HalClock.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Utf8.h>
#include <common/FsApiConstants.h>

#include <algorithm>
#include <cstdio>
#include <ctime>

namespace {

constexpr const char* VOCABULARY_PATH = "/dictionaries/vocabulary.tsv";
constexpr char HEADER[] = "time\tword\theadword\tbook\tsentence\tdefinition\n";
constexpr size_t MAX_FIELD_BYTES = 1000;

std::string currentBook;

// Tabs and line breaks would split the record, so they become spaces.
void appendField(std::string& line, const std::string& value) {
  const int len = utf8SafeTruncateBuffer(value.data(), static_cast<int>(std::min(value.size(), MAX_FIELD_BYTES)));
  for (int i = 0; i < len; ++i) {
    const char c = value[i];
    line += (c == '\t' || c == '\n' || c == '\r') ? ' ' : c;
  }
}

}  // namespace

void VocabularyLog::setBook(const std::string& title) { currentBook = title; }

const std::string& VocabularyLog::book() { return currentBook; }

void VocabularyLog::append(const std::string& word, const std::string& headword, const std::string& sentence,
                           const std::string& definition) {
  if (word.empty()) return;

  HalFile file = Storage.open(VOCABULARY_PATH, O_RDWR | O_CREAT | O_AT_END);
  if (!file) {
    LOG_ERR("VOCAB", "Failed to open %s for append", VOCABULARY_PATH);
    return;
  }
  const size_t originalSize = file.fileSize();

  // Same clock sanity window as the clippings export: an unset RTC reads 1970.
  char stamp[20] = "";
  struct tm local;
  if (halClock.localTime(local) && local.tm_year >= 100 && local.tm_year <= 199) {
    snprintf(stamp, sizeof(stamp), "%04d-%02d-%02d %02d:%02d", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
             local.tm_hour, local.tm_min);
  }

  std::string line;
  line.reserve(sizeof(HEADER) + sizeof(stamp) + word.size() + headword.size() + currentBook.size() +
               std::min(sentence.size(), MAX_FIELD_BYTES) + std::min(definition.size(), MAX_FIELD_BYTES) + 8);
  if (originalSize == 0) line += HEADER;
  line += stamp;
  line += '\t';
  appendField(line, word);
  line += '\t';
  appendField(line, headword);
  line += '\t';
  appendField(line, currentBook);
  line += '\t';
  appendField(line, sentence);
  line += '\t';
  appendField(line, definition);
  line += '\n';

  const bool ok = file.write(line.data(), line.size()) == line.size();
  const bool rolledBack = ok || file.truncate(originalSize);
  file.flush();
  if (!ok) {
    if (!rolledBack) LOG_ERR("VOCAB", "Failed to roll back partial write to %s", VOCABULARY_PATH);
    LOG_ERR("VOCAB", "Failed to write lookup to %s", VOCABULARY_PATH);
  }
}
