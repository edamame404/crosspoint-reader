#include "VocabularyLog.h"

#include <HalClock.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Utf8.h>
#include <common/FsApiConstants.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>

namespace {

constexpr const char* VOCABULARY_PATH = VocabularyLog::PATH;
constexpr char HEADER[] = "time\tword\theadword\tbook\tsentence\tdefinition\n";
constexpr size_t MAX_FIELD_BYTES = 1000;
constexpr size_t MAX_LINE_BYTES = 5300;  // six fields of at most MAX_FIELD_BYTES plus the stamp

std::string currentBook;

bool sameIgnoringCase(const std::string& a, const std::string& b) {
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(),
                    [](const unsigned char x, const unsigned char y) { return std::tolower(x) == std::tolower(y); });
}

// Columns 1 (word) and 3 (sentence) of the file's last line.
bool lastRow(HalFile& file, std::string& word, std::string& sentence) {
  const size_t size = file.fileSize();
  if (size == 0) return false;
  const size_t from = size > MAX_LINE_BYTES ? size - MAX_LINE_BYTES : 0;
  if (!file.seek(from)) return false;
  std::string tail(size - from, '\0');
  if (file.read(&tail[0], tail.size()) != static_cast<int>(tail.size())) return false;
  while (!tail.empty() && (tail.back() == '\n' || tail.back() == '\r')) tail.pop_back();
  const size_t start = tail.rfind('\n');
  const std::string line = tail.substr(start == std::string::npos ? 0 : start + 1);
  if (from > 0 && start == std::string::npos) return false;  // the last line is longer than the window
  size_t col = 0;
  size_t at = 0;
  std::string fields[5];
  for (size_t i = 0; i <= line.size() && col < 5; ++i) {
    if (i < line.size() && line[i] != '\t') continue;
    fields[col++] = line.substr(at, i - at);
    at = i + 1;
  }
  if (col < 5) return false;
  word = fields[1];
  sentence = fields[4];
  return true;
}

// Tabs and line breaks would split the record, so they become spaces.
void appendField(std::string& line, const std::string& value) {
  const int len = utf8SafeTruncateBuffer(value.data(), static_cast<int>(std::min(value.size(), MAX_FIELD_BYTES)));
  for (int i = 0; i < len; ++i) {
    const char c = value[i];
    line += (c == '\t' || c == '\n' || c == '\r') ? ' ' : c;
  }
}

}  // namespace

void VocabularyLog::recover() {
  if (!Storage.exists(VOCABULARY_PATH) && Storage.exists(TMP_PATH)) {
    LOG_ERR("VOCAB", "Restoring %s from its temp file", VOCABULARY_PATH);
    Storage.rename(TMP_PATH, VOCABULARY_PATH);
  }
}

std::string VocabularyLog::headwordFor(const std::string& word) {
  if (word.empty()) return {};
  recover();
  HalFile file = Storage.open(VOCABULARY_PATH, O_RDONLY);
  if (!file) return {};
  constexpr size_t MAX_KEEP = 256;  // longer fields cannot be a word or a headword
  std::string fields[2];
  int col = 0;
  bool header = true;  // the first line names the columns
  char buf[512];
  int n;
  while ((n = file.read(buf, sizeof(buf))) > 0) {
    for (int i = 0; i < n; ++i) {
      const char c = buf[i];
      if (c == '\n') {
        if (!header && col >= 2 && !fields[1].empty() && sameIgnoringCase(fields[0], word)) return fields[1];
        header = false;
        fields[0].clear();
        fields[1].clear();
        col = 0;
      } else if (c == '\t') {
        ++col;
      } else if (c != '\r' && col >= 1 && col <= 2 && fields[col - 1].size() < MAX_KEEP) {
        fields[col - 1] += c;
      }
    }
  }
  if (!header && col >= 2 && !fields[1].empty() && sameIgnoringCase(fields[0], word)) return fields[1];
  return {};
}

void VocabularyLog::setBook(const std::string& title) { currentBook = title; }

const std::string& VocabularyLog::book() { return currentBook; }

void VocabularyLog::append(const std::string& word, const std::string& headword, const std::string& sentence,
                           const std::string& definition) {
  if (word.empty()) return;

  recover();
  HalFile file = Storage.open(VOCABULARY_PATH, O_RDWR | O_CREAT | O_AT_END);
  if (!file) {
    LOG_ERR("VOCAB", "Failed to open %s for append", VOCABULARY_PATH);
    return;
  }
  const size_t originalSize = file.fileSize();
  if (definition.empty()) {
    // Opening the same entry again from the same place adds nothing to the card.
    std::string lastWord;
    std::string lastSentence;
    if (lastRow(file, lastWord, lastSentence) && sameIgnoringCase(lastWord, word) && lastSentence == sentence) return;
  }
  // A file edited on the Mac may have lost its final newline: the new row must not glue onto the last.
  bool needsNewline = false;
  if (originalSize > 0) {
    char last = '\n';
    needsNewline = file.seek(originalSize - 1) && file.read(&last, 1) == 1 && last != '\n';
  }
  if (!file.seek(originalSize)) return;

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
  if (needsNewline) line += '\n';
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
