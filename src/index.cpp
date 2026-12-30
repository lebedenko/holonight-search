#include "search_detail.h"

#include <QReadLocker>
#include <QRegularExpression>
#include <QWriteLocker>
#include <queue>

#include <algorithm>
#include <bit>
#include <holonight/search/index.h>
#include <limits>
#include <thread>
#include <utility>

namespace HolonightSearch {
namespace {

quint64 characterMask(QStringView text) {
  quint64 mask = 0;
  for (const QChar character : text) {
    const ushort code = character.unicode();
    if (code >= 'a' && code <= 'z') {
      mask |= quint64{1} << (code - 'a');
    } else if (code >= '0' && code <= '9') {
      mask |= quint64{1} << (26 + code - '0');
    }
  }
  return mask;
}

QString fold(const QString& text) {
  QString result;
  result.reserve(text.size());
  bool changed = false;
  for (const QChar character : text) {
    const QChar lowered = character.toCaseFolded();
    changed |= lowered != character;
    result.append(lowered);
  }
  return changed ? result : text;
}

bool boundary(const QString& text, qsizetype position) {
  if (position == 0) {
    return true;
  }
  const QChar previous = text[position - 1];
  const QChar current = text[position];
  return previous == u'/' || previous == u'.' || previous == u'_' || previous == u'-' || previous == u' ' ||
         (previous.isLower() && current.isUpper());
}

int basenameBonus(const QString& term, const QString& name, const QString& original, bool file, bool multiple) {
  int bonus = 0;
  if (file) {
    const auto dot = name.lastIndexOf(u'.');
    if (dot > 0 && dot + 1 < name.size()) {
      const auto suffix = QStringView(name).sliced(dot);
      if (suffix == term) {
        bonus += 64;
      } else if (suffix.sliced(1) == term) {
        bonus += 32;
      }
    }
  }
  if (multiple && term.size() >= 2) {
    const auto start = name.indexOf(term);
    if (start >= 0 && boundary(original, start)) {
      const auto end = start + term.size();
      bonus += 8;
      if (end == name.size() || boundary(original, end)) {
        bonus += 20;
      }
    }
  }
  return bonus;
}

struct Term {
  QString text;
  quint64 mask = 0;
  QVector<QString> swaps;
  quint64 trailingMask = 0;
  bool uniqueLetters = false;
};

bool poll(const Detail::Cancellation& cancellation, qsizetype position) {
  return (position % 1024 == 0) && cancellation.requested();
}

// Greedy scans find the earliest and latest feasible position of each
// character. Anything outside those bounds cannot belong to a complete match.
struct Bounds {
  qsizetype first;
  qsizetype last;
};

using Alignment = QVarLengthArray<Bounds, 32>;

bool findBounds(const QString& term, const QString& haystack, Alignment& bounds,
                const Detail::Cancellation& cancellation) {
  qsizetype next = 0;
  for (qsizetype i = 0; i < term.size(); ++i) {
    while (next < haystack.size() && haystack[next] != term[i]) {
      if (poll(cancellation, next)) {
        return false;
      }
      ++next;
    }
    if (next == haystack.size() || poll(cancellation, next)) {
      return false;
    }
    bounds[i].first = next++;
  }
  next = haystack.size();
  for (qsizetype i = term.size(); i > 0; --i) {
    while (haystack[next - 1] != term[i - 1]) {
      if (poll(cancellation, next)) {
        return false;
      }
      --next;
    }
    bounds[i - 1].last = --next;
    if (poll(cancellation, next)) {
      return false;
    }
  }
  return true;
}

Detail::Match contiguousMatch(const Alignment& bounds, const QString& original, bool positionsNeeded,
                              const Detail::Cancellation& cancellation) {
  const qsizetype start = bounds.first().first;
  qint64 score = 16 - start;
  bool maximum = start == 0;
  bool unique = true;
  for (qsizetype i = 0; i < bounds.size(); ++i) {
    if (bounds[i].first != start + i || poll(cancellation, i)) {
      return {};
    }
    const bool atBoundary = boundary(original, start + i);
    maximum &= atBoundary;
    unique &= bounds[i].last == start + i;
    score += (i == 0 ? 0 : 28) + (atBoundary ? 12 : 0);
  }
  if (!maximum && !unique) {
    return {};
  }
  Detail::Match direct;
  direct.score = score - (original.size() / 8);
  if (positionsNeeded) {
    direct.positions.reserve(bounds.size());
    for (qsizetype i = 0; i < bounds.size(); ++i) {
      if (poll(cancellation, i)) {
        return {};
      }
      direct.positions.append(static_cast<int>(start + i));
    }
  }
  return direct;
}

}  // namespace

// Preserve the DP predecessor and final-position tie order.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
Detail::Match Detail::matchTerm(const QString& term, const QString& original, const QString& haystack,
                                bool positionsNeeded, const Cancellation& cancellation, bool useShortcut) {
  if (term.isEmpty() || term.size() > haystack.size() || cancellation.requested()) {
    return {};
  }
  Alignment bounds(term.size());
  if (useShortcut) {
    if (!findBounds(term, haystack, bounds, cancellation)) {
      return {};
    }
    Match direct = contiguousMatch(bounds, original, positionsNeeded, cancellation);
    if (direct.score || cancellation.requested()) {
      return direct;
    }
  } else {
    for (qsizetype i = 0; i < term.size(); ++i) {
      bounds[i] = {.first = i, .last = haystack.size() - 1};
    }
  }
  const qsizetype width = haystack.size();
  using Row = QVarLengthArray<std::optional<qint64>, 64>;
  Row firstRow;
  Row secondRow;
  auto* previous = &firstRow;
  auto* current = &secondRow;
  QVector<QVector<qsizetype>> parents;
  if (positionsNeeded) {
    parents.resize(term.size());
  }
  for (qsizetype i = 0; i < term.size(); ++i) {
    const auto [first, last] = bounds[i];
    current->resize(last - first + 1);
    if (positionsNeeded) {
      parents[i].resize(current->size());
    }
    qint64 bestGapScore = 0;
    qsizetype bestGapPosition = -1;
    qsizetype next = i == 0 ? 0 : bounds[i - 1].first;
    for (qsizetype j = first; j <= last; ++j) {
      if (poll(cancellation, j)) {
        return {};
      }
      auto& cell = (*current)[j - first];
      cell.reset();
      while (i > 0 && next < j && next <= bounds[i - 1].last) {
        if (poll(cancellation, next)) {
          return {};
        }
        const auto& candidate = (*previous)[next - bounds[i - 1].first];
        if (candidate) {
          const qint64 value = *candidate + (next * 2);
          if (bestGapPosition < 0 || value > bestGapScore) {
            bestGapScore = value;
            bestGapPosition = next;
          }
        }
        ++next;
      }
      if (haystack[j] != term[i]) {
        continue;
      }
      const qint64 bonus = boundary(original, j) ? 12 : 0;
      if (i == 0) {
        cell = 16 + bonus - j;
        continue;
      }
      if (bestGapPosition < 0) {
        continue;
      }
      qint64 score = bestGapScore + 16 + bonus - ((j - 1) * 2);
      qsizetype parent = bestGapPosition;
      if (j - 1 <= bounds[i - 1].last && (*previous)[j - 1 - bounds[i - 1].first]) {
        const qint64 consecutive = *(*previous)[j - 1 - bounds[i - 1].first] + 28 + bonus;
        if (consecutive >= score) {
          score = consecutive;
          parent = j - 1;
        }
      }
      cell = score;
      if (positionsNeeded) {
        parents[i][j - first] = parent;
      }
    }
    std::swap(previous, current);
  }
  Match result;
  qsizetype position = -1;
  for (qsizetype j = 0; j < previous->size(); ++j) {
    if (poll(cancellation, j)) {
      return {};
    }
    if ((*previous)[j] > result.score) {
      result.score = (*previous)[j];
      position = j + bounds.last().first;
    }
  }
  if (!result.score) {
    return {};
  }
  *result.score -= width / 8;
  if (positionsNeeded) {
    result.positions.resize(term.size());
    for (qsizetype i = term.size(); i > 0; --i) {
      if (poll(cancellation, i)) {
        return {};
      }
      result.positions[i - 1] = static_cast<int>(position);
      if (i > 1) {
        position = parents[i - 1][position - bounds[i - 1].first];
      }
    }
  }
  return result;
}

std::shared_ptr<const Index::Batch> Index::buildBatch(QVector<Record> records) {
  auto batch = std::make_shared<Batch>();
  batch->reserve(records.size());
  for (Record& record : records) {
    IndexedRecord entry;
    entry.id = std::move(record.id);
    entry.boost = record.boost;
    entry.file = record.file;
    entry.fields.reserve(record.fields.size());
    for (Field& field : record.fields) {
      IndexedField indexed;
      indexed.value = std::move(field);
      indexed.folded = fold(indexed.value.text);
      indexed.character_mask = characterMask(indexed.folded);
      for (qsizetype i = 1; i < indexed.folded.size(); ++i) {
        if (boundary(indexed.value.text, i)) {
          indexed.boundary_mask |= characterMask(QStringView(indexed.folded).sliced(i, 1));
        }
      }
      entry.character_mask |= indexed.character_mask;
      entry.fields.append(std::move(indexed));
    }
    batch->append(std::move(entry));
  }
  return batch;
}

void Index::replace(const QString& source, QVector<Record> records) {
  QVector<std::shared_ptr<const Batch>> replacement{buildBatch(std::move(records))};
  QWriteLocker guard(&lock_);
  sources_[source].swap(replacement);
}

void Index::append(const QString& source, QVector<Record> records) {
  if (records.isEmpty()) {
    return;
  }
  auto batch = buildBatch(std::move(records));
  QWriteLocker guard(&lock_);
  sources_[source].append(std::move(batch));
}

void Index::remove(const QString& source) {
  QVector<std::shared_ptr<const Batch>> retired;
  QWriteLocker guard(&lock_);
  retired = sources_.take(source);
}

qsizetype Index::size() const {
  QReadLocker guard(&lock_);
  qsizetype count = 0;
  for (const auto& batches : sources_) {
    for (const auto& batch : batches) {
      count += batch->size();
    }
  }
  return count;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
QString normalizedQuery(const QString& query) {
  const bool sensitive = std::ranges::any_of(query, [](QChar c) { return c.isUpper(); });
  auto words = (sensitive ? query : fold(query)).split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
  std::ranges::sort(words);
  return words.join(u' ');
}

Boosts selectionBoosts(const QVector<Selection>& selections, const QString& query, qint64 nowMs) {
  const auto normalized = normalizedQuery(query);
  const auto terms = normalized.split(u' ', Qt::SkipEmptyParts);
  Boosts result;
  constexpr qint64 week = 7 * 24 * 60 * 60 * 1000;
  for (const auto& selection : selections) {
    if (selection.timestampMs <= 0 || selection.timestampMs > nowMs || normalized.isEmpty()) {
      continue;
    }
    const auto age = (nowMs - selection.timestampMs) / week;
    if (age >= 4) {
      continue;
    }
    const auto previous = normalizedQuery(selection.query);
    int points = 2;
    if (previous == normalized) {
      points += 10;
    } else {
      const auto earlier = previous.split(u' ', Qt::SkipEmptyParts);
      if (earlier.size() == terms.size() && std::ranges::equal(terms, earlier, [](const QString& a, const QString& b) {
            return a.startsWith(b) || b.startsWith(a);
          })) {
        points += 4;
      }
    }
    auto& boost = result[selection.source][selection.id];
    boost = std::min(32, boost + (points >> age));
  }
  return result;
}

QVector<Result> Index::search(const QString& query, Options options) const {
  const Detail::Cancellation cancellation{.flag = options.cancelled, .stop = {}};
  if (cancellation.requested() || options.limit <= 0 || query.trimmed().isEmpty()) {
    return {};
  }
  const bool caseSensitive = std::ranges::any_of(query, [](QChar character) { return character.isUpper(); });
  QVector<Term> terms;
  for (const QString& part : query.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts)) {
    if (cancellation.requested()) {
      return {};
    }
    const QString text = caseSensitive ? part : fold(part);
    const auto folded = caseSensitive ? fold(text) : text;
    Term term{.text = text, .mask = characterMask(folded), .swaps = {}};
    if (std::ranges::all_of(folded, [](QChar c) { return c.unicode() < 128 && c.isLetterOrNumber(); })) {
      term.trailingMask = characterMask(QStringView(folded).sliced(1));
      term.uniqueLetters = std::popcount(term.mask) == text.size();
    } else {
      term.trailingMask = ~quint64{0};
    }
    if (options.adjacentSwaps && text.size() >= 4 && text.size() <= 64) {
      for (qsizetype i = 1; i < text.size(); ++i) {
        if (cancellation.requested()) {
          return {};
        }
        if (text[i - 1].isLetter() && text[i].isLetter() && text[i - 1] != text[i]) {
          QString variant = text;
          std::swap(variant[i - 1], variant[i]);
          term.swaps.append(std::move(variant));
        }
      }
    }
    terms.append(std::move(term));
  }

  quint64 requiredMask = 0;
  for (const auto& term : std::as_const(terms)) {
    requiredMask |= term.mask;
  }
  struct Group {
    QString source;
    std::shared_ptr<const Batch> batch;
    qsizetype end;
  };
  QVector<Group> groups;
  qsizetype count = 0;
  {
    QReadLocker guard(&lock_);
    for (auto source = sources_.cbegin(); source != sources_.cend(); ++source) {
      if (!options.source.isEmpty() && source.key() != options.source) {
        continue;
      }
      for (const auto& batch : source.value()) {
        count += batch->size();
        groups.append({.source = source.key(), .batch = batch, .end = count});
      }
    }
  }
  if (count == 0 || cancellation.requested()) {
    return {};
  }

  struct Selection {
    const IndexedField* field = nullptr;
    Detail::Match match;
  };
  auto selectField = [&](const IndexedRecord& record, const Term& term, const QString& spelling, bool positionsNeeded,
                         const Detail::Cancellation& cancel) {
    Selection winner;
    auto matchField = [&](const IndexedField& field, bool positions) {
      const auto& haystack = caseSensitive ? field.value.text : field.folded;
      // A prefix reaches the maximum score when no later term character can earn a boundary bonus.
      if (!positions && spelling == term.text && term.trailingMask != ~quint64{0} && haystack.startsWith(spelling) &&
          (field.boundary_mask & term.trailingMask) == 0) {
        return Detail::Match{.score = 28 * spelling.size() - haystack.size() / 8, .positions = {}};
      }
      return Detail::matchTerm(spelling, field.value.text, haystack, positions, cancel);
    };
    auto winsTie = [&](const IndexedField& field, Detail::Match& match) {
      if (field.value.name != winner.field->value.name) {
        return field.value.name < winner.field->value.name;
      }
      if (!positionsNeeded) {
        return false;
      }
      // Only indistinguishable finalists need positions to break a tie.
      if (winner.match.positions.isEmpty()) {
        winner.match.positions = matchField(*winner.field, true).positions;
      }
      match.positions = matchField(field, true).positions;
      return match.positions < winner.match.positions;
    };
    for (const IndexedField& field : record.fields) {
      if (cancel.requested()) {
        return Selection{};
      }
      if ((field.character_mask & term.mask) != term.mask) {
        continue;
      }
      const bool basename = options.profile == Profile::Path && field.value.name == QStringLiteral("name");
      if (!basename && winner.match.score) {
        const qsizetype boundaries =
            term.uniqueLetters ? 1 + std::popcount(field.boundary_mask & term.mask) : spelling.size();
        const auto maximum =
            28 * spelling.size() - 12 + 12 * boundaries - field.value.text.size() / 8 + field.value.weight;
        if (maximum < *winner.match.score) {
          continue;
        }
      }
      auto match = matchField(field, false);
      if (!match.score) {
        continue;
      }
      *match.score += field.value.weight;
      if (basename) {
        *match.score += 60 + basenameBonus(spelling, caseSensitive ? field.value.text : field.folded, field.value.text,
                                           record.file, terms.size() > 1);
      }
      if (match.score < winner.match.score || (match.score == winner.match.score && !winsTie(field, match))) {
        continue;
      }
      winner = {.field = &field, .match = std::move(match)};
    }
    if (positionsNeeded && winner.field != nullptr && winner.match.positions.isEmpty()) {
      winner.match.positions = matchField(*winner.field, true).positions;
    }
    return winner;
  };

  auto selectTerm = [&](const IndexedRecord& record, const Term& term, bool positionsNeeded,
                        const Detail::Cancellation& cancel) {
    auto winner = selectField(record, term, term.text, positionsNeeded, cancel);
    if (winner.match.score) {
      return winner;
    }
    for (const auto& variant : term.swaps) {
      if (cancel.requested()) {
        return Selection{};
      }
      auto corrected = selectField(record, term, variant, positionsNeeded, cancel);
      if (corrected.match.score > winner.match.score) {
        winner = std::move(corrected);
      }
    }
    if (winner.match.score) {
      *winner.match.score -= 48;
    }
    return winner;
  };

  // Run the shortest terms first for rejection, retaining the original
  // term order when reconstructing the selected highlights.
  QVector<const Term*> scoringTerms;
  for (const auto& term : std::as_const(terms)) {
    scoringTerms.append(&term);
  }
  std::ranges::stable_sort(scoringTerms, {}, [](const Term* term) { return term->text.size(); });
  struct Ranked {
    const QString* source;
    const IndexedRecord* record;
    qint64 score;
  };
  auto better = [](const Ranked& left, const Ranked& right) {
    if (left.score != right.score) {
      return left.score > right.score;
    }
    if (*left.source != *right.source) {
      return *left.source < *right.source;
    }
    return left.record->id < right.record->id;
  };
  using Heap = std::priority_queue<Ranked, std::vector<Ranked>, decltype(better)>;
  auto retain = [&](Heap& heap, const Ranked& candidate) {
    if (heap.size() < static_cast<size_t>(options.limit)) {
      heap.push(candidate);
    } else if (better(candidate, heap.top())) {
      heap.pop();
      heap.push(candidate);
    }
  };
  const bool filtering = options.order == Order::Input;
  QVector<Ranked> ordered;
  if (filtering) {
    std::ranges::stable_sort(groups, {}, &Group::source);
  }
  const auto hardware = std::max(1U, std::thread::hardware_concurrency());
  const int workers = filtering ? 1 : static_cast<int>(std::min<qsizetype>({1 + ((count - 1) / 8192), 8, hardware}));
  std::vector<Heap> partial(static_cast<size_t>(workers));
  // Distribute the remainder over the first ranges, even inside a single batch.
  auto offset = [&](int worker) { return (worker * (count / workers)) + std::min<qsizetype>(worker, count % workers); };
  Detail::runWorkers(workers, options.cancelled, [&](int worker, const Detail::Cancellation& cancel) {
    auto& heap = partial[static_cast<size_t>(worker)];
    const qsizetype begin = offset(worker);
    const qsizetype end = offset(worker + 1);
    for (const Group& group : std::as_const(groups)) {
      const qsizetype base = group.end - group.batch->size();
      if (group.end <= begin) {
        continue;
      }
      if (base >= end) {
        break;
      }
      const auto boosts = options.boosts ? options.boosts->constFind(group.source) : Boosts::const_iterator{};
      const bool boosted = options.boosts && boosts != options.boosts->cend();
      const qsizetype last = std::min(end, group.end) - base;
      for (qsizetype i = std::max(begin, base) - base; i < last; ++i) {
        if (cancel.requested()) {
          return;
        }
        const IndexedRecord& record = group.batch->at(i);
        if ((record.character_mask & requiredMask) != requiredMask) {
          continue;
        }
        qint64 score = record.boost;
        bool matched = true;
        for (const Term* term : std::as_const(scoringTerms)) {
          const auto selection = selectTerm(record, *term, false, cancel);
          if (!selection.match.score) {
            matched = false;
            break;
          }
          score += *selection.match.score;
        }
        if (matched) {
          if (boosted) {
            score += boosts->value(record.id);
          }
          const Ranked candidate{.source = &group.source, .record = &record, .score = score};
          if (filtering) {
            ordered.append(candidate);
            if (ordered.size() == options.limit) {
              return;
            }
          } else {
            retain(heap, candidate);
          }
        }
      }
    }
  });

  Heap best;
  for (auto& heap : partial) {
    while (!heap.empty()) {
      if (cancellation.requested()) {
        return {};
      }
      retain(best, heap.top());
      heap.pop();
    }
  }
  ordered.reserve(ordered.size() + static_cast<qsizetype>(best.size()));
  while (!best.empty()) {
    ordered.append(best.top());
    best.pop();
  }
  if (!filtering) {
    std::ranges::reverse(ordered);
  }
  QVector<Result> results;
  results.reserve(ordered.size());
  for (const auto& ranked : std::as_const(ordered)) {
    Result result{
        .source = *ranked.source,
        .id = ranked.record->id,
        .score = static_cast<int>(
            std::clamp<qint64>(ranked.score, std::numeric_limits<int>::min(), std::numeric_limits<int>::max())),
        .highlights = {},
    };
    for (const Term& term : std::as_const(terms)) {
      auto selection = selectTerm(*ranked.record, term, true, cancellation);
      if (cancellation.requested()) {
        return {};
      }
      const QString& name = selection.field->value.name;
      auto existing =
          std::ranges::find_if(result.highlights, [&](const Highlight& highlight) { return highlight.field == name; });
      if (existing == result.highlights.end()) {
        result.highlights.append({.field = name, .positions = std::move(selection.match.positions)});
      } else {
        existing->positions += selection.match.positions;
      }
    }
    results.append(std::move(result));
  }
  return cancellation.requested() ? QVector<Result>{} : results;
}

}  // namespace HolonightSearch
