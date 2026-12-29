#include "search_detail.h"

#include <QReadLocker>
#include <QRegularExpression>
#include <QWriteLocker>
#include <queue>

#include <algorithm>
#include <holonight/search/index.h>
#include <limits>
#include <thread>
#include <utility>

namespace HolonightSearch {
namespace {

quint64 characterMask(const QString& text) {
  quint64 mask = 0;
  for (const QChar character : text) {
    const ushort code = character.toCaseFolded().unicode();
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

struct Term {
  QString text;
  quint64 mask = 0;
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
    entry.fields.reserve(record.fields.size());
    for (Field& field : record.fields) {
      IndexedField indexed;
      indexed.value = std::move(field);
      indexed.folded = fold(indexed.value.text);
      indexed.character_mask = characterMask(indexed.folded);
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
    terms.append({.text = text, .mask = characterMask(text)});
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
  auto selectField = [&](const IndexedRecord& record, const Term& term, bool positionsNeeded,
                         const Detail::Cancellation& cancel) {
    Selection winner;
    auto matchField = [&](const IndexedField& field, bool positions) {
      return Detail::matchTerm(term.text, field.value.text, caseSensitive ? field.value.text : field.folded, positions,
                               cancel);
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
      auto match = matchField(field, false);
      if (!match.score) {
        continue;
      }
      *match.score += field.value.weight;
      if (options.profile == Profile::Path && field.value.name == QStringLiteral("name")) {
        *match.score += 60;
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
  const auto hardware = std::max(1U, std::thread::hardware_concurrency());
  const int workers = static_cast<int>(std::min<qsizetype>({1 + ((count - 1) / 8192), 8, hardware}));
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
      const qsizetype last = std::min(end, group.end) - base;
      for (qsizetype i = std::max(begin, base) - base; i < last; ++i) {
        if (cancel.requested()) {
          return;
        }
        const IndexedRecord& record = group.batch->at(i);
        if (std::ranges::any_of(std::as_const(terms),
                                [&](const Term& term) { return (record.character_mask & term.mask) != term.mask; })) {
          continue;
        }
        qint64 score = record.boost;
        bool matched = true;
        for (const Term& term : std::as_const(terms)) {
          const auto selection = selectField(record, term, false, cancel);
          if (!selection.match.score) {
            matched = false;
            break;
          }
          score += *selection.match.score;
        }
        if (matched) {
          retain(heap, {.source = &group.source, .record = &record, .score = score});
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
  QVector<Result> results;
  results.reserve(static_cast<qsizetype>(best.size()));
  while (!best.empty()) {
    const Ranked ranked = best.top();
    best.pop();
    Result result{
        .source = *ranked.source,
        .id = ranked.record->id,
        .score = static_cast<int>(
            std::clamp<qint64>(ranked.score, std::numeric_limits<int>::min(), std::numeric_limits<int>::max())),
        .highlights = {},
    };
    for (const Term& term : std::as_const(terms)) {
      auto selection = selectField(*ranked.record, term, true, cancellation);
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
  std::ranges::reverse(results);
  return cancellation.requested() ? QVector<Result>{} : results;
}

}  // namespace HolonightSearch
