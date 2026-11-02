#include "VocabularyReview.h"

#include <HalClock.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <Logging.h>
#include <common/FsApiConstants.h>
#include <esp_system.h>

#include "VocabularyLog.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace {

constexpr const char* WORDS_PATH = VocabularyLog::PATH;
constexpr const char* REVIEW_DIR = "/.crosspoint";
constexpr const char* REVIEW_PATH = "/.crosspoint/vocabulary-review.tsv";
constexpr const char* REVIEW_TMP_PATH = "/.crosspoint/vocabulary-review.tmp";
constexpr int NEW_CARDS_PER_DAY = 20;
constexpr size_t MAX_SESSION_CARDS = 200;
constexpr size_t MAX_WORDS = 5000;
constexpr size_t MAX_ENTRY_LINE = 5300;  // VocabularyLog caps each field at 1000 bytes
constexpr size_t MIN_REVIEW_LINE = 19;   // "00000000\t0\t0\t0\t0\t0\n"
constexpr uint8_t START_EASE10 = 25;     // SM-2 ease 2.5, kept in tenths
constexpr uint8_t MIN_EASE10 = 13;
constexpr uint32_t MAX_INTERVAL = 3650;
constexpr uint32_t FNV_OFFSET = 2166136261u;

struct State {
  uint32_t key;
  uint16_t due;       // day number
  uint16_t firstDay;  // day of the first rating, for the new-cards-per-day cap
  uint16_t interval;  // days
  uint8_t ease10;
  uint8_t reps;  // successful reviews since the last Again
};

struct Seen {
  uint32_t key;
  uint32_t offset;
  uint32_t defOffset;  // last line of the word that carries a definition, or 0
};

std::vector<State> states;  // sorted by key

uint32_t fnvStep(uint32_t h, uint8_t c) {
  if (c >= 'A' && c <= 'Z') c += 32;
  return (h ^ c) * 16777619u;
}

// Key of one vocabulary line as its bytes stream by: the headword (column
// 2), else the word (column 1).
struct LineHasher {
  int col = 0;
  uint32_t wordHash = FNV_OFFSET;
  uint32_t headHash = FNV_OFFSET;
  bool hasWord = false;
  bool hasHead = false;
  bool hasDefinition = false;  // column 5 is not empty

  void feed(const uint8_t c) {
    if (c == '\t') {
      ++col;
    } else if (c != '\r' && c != '\n') {
      if (col == 1) {
        wordHash = fnvStep(wordHash, c);
        hasWord = true;
      } else if (col == 2) {
        headHash = fnvStep(headHash, c);
        hasHead = true;
      } else if (col == 5) {
        hasDefinition = true;
      }
    }
  }
  bool hasKey() const { return hasWord || hasHead; }
  uint32_t key() const { return hasHead ? headHash : wordHash; }
};

// Days since 1970-01-01 for a proleptic Gregorian date (H. Hinnant's days_from_civil).
int32_t daysFromCivil(int y, const unsigned m, const unsigned d) {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int32_t>(doe) - 719468;
}

bool heapAllows(const size_t bytes) { return HalMemory::getDefaultHeap().largestBlockBytes > bytes + 16 * 1024; }

State* findState(const uint32_t key) {
  const auto it =
      std::lower_bound(states.begin(), states.end(), key, [](const State& s, const uint32_t k) { return s.key < k; });
  return it != states.end() && it->key == key ? &*it : nullptr;
}

int formatState(const State& s, char* out, const size_t size) {
  return snprintf(out, size, "%08lx\t%u\t%u\t%u\t%u\t%u\n", static_cast<unsigned long>(s.key), s.due, s.firstDay,
                  s.interval, s.ease10, s.reps);
}

bool appendState(const State& s) {
  Storage.ensureDirectoryExists(REVIEW_DIR);
  HalFile file = Storage.open(REVIEW_PATH, O_RDWR | O_CREAT | O_AT_END);
  if (!file) {
    LOG_ERR("VOCAB", "Failed to open %s", REVIEW_PATH);
    return false;
  }
  char line[64];
  const int len = formatState(s, line, sizeof(line));
  const size_t originalSize = file.fileSize();
  const bool ok = len > 0 && file.write(line, static_cast<size_t>(len)) == static_cast<size_t>(len);
  if (!ok && !file.truncate(originalSize)) LOG_ERR("VOCAB", "Failed to roll back a partial line in %s", REVIEW_PATH);
  file.flush();
  if (!ok) LOG_ERR("VOCAB", "Failed to write %s", REVIEW_PATH);
  return ok;
}

// The log only grows; once most of it is superseded lines, rewrite it with one
// line per word. A failure keeps the old log, which still holds the same state.
void compactLog() {
  HalFile file = Storage.open(REVIEW_TMP_PATH, O_RDWR | O_CREAT | O_TRUNC);
  if (!file) return;
  char line[64];
  bool ok = true;
  for (const State& s : states) {
    const int len = formatState(s, line, sizeof(line));
    if (len <= 0 || file.write(line, static_cast<size_t>(len)) != static_cast<size_t>(len)) {
      ok = false;
      break;
    }
  }
  file.flush();
  file.close();
  if (!ok || !Storage.replaceFile(REVIEW_TMP_PATH, REVIEW_PATH)) {
    Storage.remove(REVIEW_TMP_PATH);
    LOG_ERR("VOCAB", "Review log compaction failed");
  }
}

bool loadStates() {
  std::vector<State>{}.swap(states);
  if (!Storage.exists(REVIEW_PATH) && Storage.exists(REVIEW_TMP_PATH)) {
    // A power cut between compactLog's remove and rename: the temp file is the whole log.
    LOG_ERR("VOCAB", "Restoring %s from its temp file", REVIEW_PATH);
    Storage.rename(REVIEW_TMP_PATH, REVIEW_PATH);
  }
  HalFile file = Storage.open(REVIEW_PATH, O_RDONLY);
  if (!file) return true;  // nothing reviewed yet
  // Compaction keeps the log under about two lines per word; a larger file is read up to the cap.
  const size_t capacity = std::min(file.fileSize() / MIN_REVIEW_LINE + 1, MAX_WORDS * 2);
  if (!heapAllows(capacity * sizeof(State))) return false;
  std::vector<State> log;
  log.reserve(capacity);

  char buf[256];
  char line[64];
  size_t len = 0;
  int n;
  while ((n = file.read(buf, sizeof(buf))) > 0 && log.size() < capacity) {
    for (int i = 0; i < n && log.size() < capacity; ++i) {
      if (buf[i] != '\n') {
        if (len + 1 < sizeof(line)) line[len++] = buf[i];
        continue;
      }
      line[len] = '\0';
      len = 0;
      unsigned long key;
      unsigned due, first, interval, ease, reps;
      if (sscanf(line, "%lx\t%u\t%u\t%u\t%u\t%u", &key, &due, &first, &interval, &ease, &reps) != 6) continue;
      log.push_back(State{static_cast<uint32_t>(key), static_cast<uint16_t>(due), static_cast<uint16_t>(first),
                          static_cast<uint16_t>(interval), static_cast<uint8_t>(ease), static_cast<uint8_t>(reps)});
    }
  }
  file.close();

  // Last line per word wins.
  const size_t lines = log.size();
  std::stable_sort(log.begin(), log.end(), [](const State& a, const State& b) { return a.key < b.key; });
  size_t out = 0;
  for (size_t i = 0; i < log.size(); ++i) {
    if (i + 1 < log.size() && log[i + 1].key == log[i].key) continue;
    log[out++] = log[i];
  }
  log.resize(out);  // the surplus capacity goes with release()
  states.swap(log);
  if (lines > 2 * states.size() + 100) compactLog();
  return true;
}

// Streams the first line of each headword into `seen` (sorted by key),
// deduplicating as the file goes by so memory follows the number of distinct
// words, not the number of lookups. `full` reports the MAX_WORDS cap.
VocabularyReview::Result scanWords(std::vector<Seen>& seen, bool& full) {
  using Result = VocabularyReview::Result;
  VocabularyLog::recover();
  HalFile file = Storage.open(WORDS_PATH, O_RDONLY);
  if (!file) return Result::Ok;  // no lookups saved yet

  if (!heapAllows(64 * sizeof(Seen))) return Result::LowMemory;
  seen.reserve(64);

  char head[8] = {};
  const int headLen = file.read(head, sizeof(head));
  const bool hasHeader = (headLen >= 5 && memcmp(head, "time\t", 5) == 0) ||
                         (headLen >= 8 && memcmp(head, "\xEF\xBB\xBFtime\t", 8) == 0);  // Mac editors add a BOM
  if (!file.seek(0)) return Result::ReadError;

  char buf[512];
  uint32_t pos = 0;
  uint32_t lineStart = 0;
  LineHasher hasher;
  int n;
  while ((n = file.read(buf, sizeof(buf))) > 0) {
    for (int i = 0; i < n; ++i, ++pos) {
      const uint8_t c = static_cast<uint8_t>(buf[i]);
      if (c == '\n') {
        if (hasher.hasKey() && !(hasHeader && lineStart == 0)) {
          const uint32_t key = hasher.key();
          const auto it = std::lower_bound(seen.begin(), seen.end(), key,
                                           [](const Seen& s, const uint32_t k) { return s.key < k; });
          if (it != seen.end() && it->key == key) {
            if (hasher.hasDefinition) it->defOffset = lineStart;  // the latest answer wins
          } else if (seen.size() >= MAX_WORDS) {
            full = true;
          } else if (seen.size() == seen.capacity() && !heapAllows(seen.capacity() * 2 * sizeof(Seen))) {
            return Result::LowMemory;
          } else {
            seen.insert(it, Seen{key, lineStart, hasher.hasDefinition ? lineStart : 0});
          }
        }
        lineStart = pos + 1;
        hasher = LineHasher{};
      } else {
        hasher.feed(c);
      }
    }
  }
  if (n < 0) return Result::ReadError;
  return Result::Ok;
}

}  // namespace

int32_t VocabularyReview::today() {
  struct tm local;
  if (!halClock.localTime(local) || local.tm_year < 100 || local.tm_year > 199) return -1;
  return daysFromCivil(local.tm_year + 1900, static_cast<unsigned>(local.tm_mon + 1),
                       static_cast<unsigned>(local.tm_mday));
}

VocabularyReview::Result VocabularyReview::buildSession(const int32_t day, Session& out) {
  out = Session{};
  if (day < 0 || day > 65535 - static_cast<int32_t>(MAX_INTERVAL)) return Result::NoClock;
  if (!loadStates()) return Result::LowMemory;

  std::vector<Seen> seen;
  bool full = false;
  if (const Result scanned = scanWords(seen, full); scanned != Result::Ok) return scanned;
  if (full) LOG_ERR("VOCAB", "More than %u words; the rest are not reviewed", static_cast<unsigned>(MAX_WORDS));

  out.totalWords = static_cast<int>(seen.size());
  std::sort(seen.begin(), seen.end(), [](const Seen& a, const Seen& b) { return a.offset < b.offset; });

  int newAllowed = NEW_CARDS_PER_DAY;
  for (const State& s : states) {
    if (s.firstDay == day) --newAllowed;
  }

  struct DueCard {
    Card card;
    uint16_t due;
  };
  std::vector<DueCard> due;
  std::vector<Card> fresh;
  const auto earlierDue = [](const DueCard& a, const DueCard& b) { return a.due < b.due; };
  if (!heapAllows(2 * MAX_SESSION_CARDS * sizeof(DueCard) + NEW_CARDS_PER_DAY * sizeof(Card))) return Result::LowMemory;
  due.reserve(2 * MAX_SESSION_CARDS);
  fresh.reserve(NEW_CARDS_PER_DAY);
  int32_t nextDue = INT32_MAX;
  for (const Seen& s : seen) {
    if (const State* state = findState(s.key)) {
      if (state->due <= day) {
        due.push_back(DueCard{Card{s.key, s.offset, false, s.defOffset}, state->due});
        if (due.size() >= 2 * MAX_SESSION_CARDS) {
          // Only the earliest-due MAX_SESSION_CARDS make the session: keep those, so a
          // long break with thousands overdue does not grow the list past the heap.
          std::nth_element(due.begin(), due.begin() + MAX_SESSION_CARDS, due.end(), earlierDue);
          due.resize(MAX_SESSION_CARDS);
        }
      } else {
        nextDue = std::min<int32_t>(nextDue, state->due);
      }
    } else if (newAllowed > 0) {
      fresh.push_back(Card{s.key, s.offset, true, s.defOffset});
      --newAllowed;
    }
  }
  std::vector<Seen>{}.swap(seen);

  std::stable_sort(due.begin(), due.end(), earlierDue);
  out.cards.reserve(std::min(due.size() + fresh.size(), MAX_SESSION_CARDS));
  for (const DueCard& d : due) {
    if (out.cards.size() >= MAX_SESSION_CARDS) break;
    out.cards.push_back(d.card);
    ++out.dueCount;
  }
  for (const Card& c : fresh) {
    if (out.cards.size() >= MAX_SESSION_CARDS) break;
    out.cards.push_back(c);
    ++out.newCount;
  }
  // Random order, so the cards do not come up in the order the words were met.
  for (size_t i = out.cards.size(); i > 1; --i) {
    std::swap(out.cards[i - 1], out.cards[esp_random() % i]);
  }
  if (out.cards.empty() && nextDue != INT32_MAX) out.daysUntilNext = nextDue - day;
  return Result::Ok;
}

namespace {

// Rows logged by earlier builds may carry Wiktionary's inline style rules
// (".mw-parser-output .defdate{font-size:smaller}") as text.
void stripLeakedCss(std::string& text) {
  static constexpr const char* MARK = ".mw-parser-output";
  for (size_t at = text.find(MARK); at != std::string::npos; at = text.find(MARK, at)) {
    const size_t close = text.find('}', at);
    if (close == std::string::npos) {
      text.erase(at);
      break;
    }
    size_t from = at;
    while (from > 0 && std::isspace(static_cast<unsigned char>(text[from - 1]))) --from;
    text.erase(from, close + 1 - from);
    at = from;
  }
}

}  // namespace

bool VocabularyReview::readEntry(const uint32_t offset, Entry& out) {
  out = Entry{};
  HalFile file = Storage.open(WORDS_PATH, O_RDONLY);
  if (!file || !file.seek(offset)) return false;
  std::string line;
  line.reserve(512);
  char buf[256];
  bool done = false;
  int n;
  while (!done && (n = file.read(buf, sizeof(buf))) > 0) {
    for (int i = 0; i < n; ++i) {
      if (buf[i] == '\n') {
        done = true;
        break;
      }
      if (buf[i] != '\r' && line.size() < MAX_ENTRY_LINE) line += buf[i];
    }
  }
  std::string* fields[] = {nullptr, &out.word, &out.headword, &out.book, &out.sentence, &out.definition};
  size_t start = 0;
  size_t col = 0;
  for (size_t i = 0; i <= line.size() && col < 6; ++i) {
    if (i < line.size() && line[i] != '\t') continue;
    if (fields[col]) fields[col]->assign(line, start, i - start);
    ++col;
    start = i + 1;
  }
  stripLeakedCss(out.definition);
  return !out.word.empty() || !out.headword.empty();
}

VocabularyReview::Result VocabularyReview::refreshOffsets(std::vector<Card>& cards) {
  std::vector<Seen> seen;
  bool full = false;
  if (const Result scanned = scanWords(seen, full); scanned != Result::Ok) return scanned;
  size_t kept = 0;
  for (const Card& card : cards) {
    const auto it = std::lower_bound(seen.begin(), seen.end(), card.key,
                                     [](const Seen& s, const uint32_t k) { return s.key < k; });
    if (it == seen.end() || it->key != card.key) continue;
    cards[kept] = Card{card.key, it->offset, card.isNew, it->defOffset};
    ++kept;
  }
  cards.resize(kept);
  return Result::Ok;
}

VocabularyReview::Result VocabularyReview::listWords(std::vector<Card>& out) {
  out.clear();
  std::vector<Seen> seen;
  bool full = false;
  if (const Result scanned = scanWords(seen, full); scanned != Result::Ok) return scanned;
  std::sort(seen.begin(), seen.end(), [](const Seen& a, const Seen& b) { return a.offset < b.offset; });
  if (!heapAllows(seen.size() * sizeof(Card))) return Result::LowMemory;
  out.reserve(seen.size());
  for (const Seen& s : seen) out.push_back(Card{s.key, s.offset, false, s.defOffset});
  return Result::Ok;
}

bool VocabularyReview::remove(const uint32_t key, const std::string& word, const std::string& headword) {
  VocabularyLog::recover();
  if (!heapAllows(MAX_ENTRY_LINE + 1024)) return false;
  HalFile in = Storage.open(WORDS_PATH, O_RDONLY);
  if (!in) return false;
  Storage.ensureDirectoryExists(REVIEW_DIR);
  HalFile out = Storage.open(VocabularyLog::TMP_PATH, O_RDWR | O_CREAT | O_TRUNC);
  if (!out) return false;

  // The name the key was made from; a line goes only when its own name matches too.
  const std::string& name = headword.empty() ? word : headword;
  const auto sameName = [&](const std::string& line) {
    const size_t wordAt = line.find('\t');
    if (wordAt == std::string::npos) return false;
    const size_t headAt = line.find('\t', wordAt + 1);
    const size_t headEnd = headAt == std::string::npos ? headAt : line.find('\t', headAt + 1);
    std::string lineName = headAt == std::string::npos ? "" : line.substr(headAt + 1, headEnd - headAt - 1);
    if (lineName.empty()) lineName = line.substr(wordAt + 1, headAt - wordAt - 1);
    return lineName.size() == name.size() &&
           std::equal(lineName.begin(), lineName.end(), name.begin(), [](const unsigned char a, const unsigned char b) {
             return std::tolower(a) == std::tolower(b);
           });
  };

  // Copy line by line, skipping the word's lines; the header line stays.
  std::string line;
  line.reserve(512);
  bool ok = true;
  bool first = true;
  const auto flushLine = [&] {
    if (line.empty()) return;
    const bool header = first && (line.compare(0, 5, "time\t") == 0 || line.compare(0, 8, "\xEF\xBB\xBFtime\t") == 0);
    first = false;
    LineHasher hasher;
    for (const char c : line) hasher.feed(static_cast<uint8_t>(c));
    if (header || !hasher.hasKey() || hasher.key() != key || !sameName(line)) {
      ok = out.write(line.data(), line.size()) == line.size();
    }
    line.clear();
  };
  char buf[512];
  int n = 0;
  while (ok && (n = in.read(buf, sizeof(buf))) > 0) {
    for (int i = 0; i < n && ok; ++i) {
      if (line.size() >= MAX_ENTRY_LINE) {
        ok = false;  // not a file this code wrote; leave it alone
        break;
      }
      line += buf[i];
      if (buf[i] == '\n') flushLine();
    }
  }
  if (n < 0) ok = false;
  if (ok) flushLine();  // a last line without a newline
  in.close();
  out.flush();
  out.close();
  if (!ok || !Storage.replaceFile(VocabularyLog::TMP_PATH, WORDS_PATH)) {
    Storage.remove(VocabularyLog::TMP_PATH);
    LOG_ERR("VOCAB", "Removing a word failed");
    return false;
  }
  return true;
}

bool VocabularyReview::rate(const uint32_t key, const Rating rating, const int32_t day) {
  State* existing = findState(key);
  State next = existing ? *existing
                        : State{key, static_cast<uint16_t>(day), static_cast<uint16_t>(day), 0, START_EASE10, 0};
  const bool again = rating == Rating::Again;
  if (again) {
    next.ease10 = static_cast<uint8_t>(std::max<int>(MIN_EASE10, next.ease10 - 2));
    next.reps = 0;
    next.interval = 0;
    next.due = static_cast<uint16_t>(day);
  } else {
    uint32_t interval;
    if (next.reps == 0) {
      interval = 1;
    } else if (next.reps == 1) {
      interval = 3;
    } else {
      interval = std::max<uint32_t>(next.interval + 1u, (next.interval * next.ease10 + 5u) / 10u);
    }
    next.interval = static_cast<uint16_t>(std::min(interval, MAX_INTERVAL));
    if (next.reps < 255) ++next.reps;
    next.due = static_cast<uint16_t>(day + next.interval);
  }

  if (existing) {
    *existing = next;
  } else if (heapAllows(sizeof(State) * (states.size() + 1))) {
    const auto it = std::lower_bound(states.begin(), states.end(), key,
                                     [](const State& s, const uint32_t k) { return s.key < k; });
    states.insert(it, next);
  }
  appendState(next);  // a failed write is logged there; the session goes on from the state in memory
  return again;
}

void VocabularyReview::release() { std::vector<State>{}.swap(states); }
