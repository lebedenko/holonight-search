#pragma once

#include <QHash>
#include <QReadWriteLock>
#include <QString>
#include <QVarLengthArray>
#include <QVector>

#include <atomic>
#include <memory>

namespace HolonightSearch {

struct Field {
  QString name;
  QString text;
  int weight = 0;
};

struct Record {
  QString id;
  QVector<Field> fields;
  int boost = 0;
  bool file = false;
};

// Preserve the public enum representation.
// NOLINTNEXTLINE(performance-enum-size)
enum class Profile { General, Path };

enum class Order { Ranked, Input };

struct Selection {
  QString source;
  QString id;
  QString query;
  qint64 timestampMs;
};

using Boosts = QHash<QString, QHash<QString, int>>;
QString normalizedQuery(const QString& query);
Boosts selectionBoosts(const QVector<Selection>& selections, const QString& query, qint64 nowMs);

struct Options {
  int limit = 80;
  Profile profile = Profile::General;
  const std::atomic_bool* cancelled = nullptr;
  QString source;  // Empty searches every source.
  // Input keeps batch and record order within each source, with sources sorted by name.
  Order order = Order::Ranked;
  std::shared_ptr<const Boosts> boosts;
  bool adjacentSwaps = false;
};

struct Highlight {
  QString field;
  QVector<int> positions;
};

struct Result {
  QString source;
  QString id;
  int score = 0;
  QVector<Highlight> highlights;
};

// Each batch is immutable after publication. Search takes a coherent snapshot of
// batch pointers, so append and replacement do not invalidate an active query.
class Index {
 public:
  void replace(const QString& source, QVector<Record> records);
  void append(const QString& source, QVector<Record> records);
  void remove(const QString& source);
  QVector<Result> search(const QString& query, Options options = {}) const;
  qsizetype size() const;

 private:
  struct IndexedField {
    Field value;
    QString folded;
    quint64 character_mask = 0;
    quint64 boundary_mask = 0;
  };
  struct IndexedRecord {
    QString id;
    QVarLengthArray<IndexedField, 2> fields;
    int boost = 0;
    bool file = false;
    quint64 character_mask = 0;
  };
  using Batch = QVector<IndexedRecord>;
  static std::shared_ptr<const Batch> buildBatch(QVector<Record> records);
  QHash<QString, QVector<std::shared_ptr<const Batch>>> sources_;
  mutable QReadWriteLock lock_;
};

}  // namespace HolonightSearch
