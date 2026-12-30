#include <QElapsedTimer>
#include <QFile>
#include <QTextStream>

#include <algorithm>
#include <array>
#include <future>
#include <holonight/search/index.h>
#include <iostream>
#include <span>
#include <sys/resource.h>

using namespace HolonightSearch;

namespace {
// Experimental only. A posting is a necessary condition, so every candidate still
// goes through the regular index. The benchmark corpus uses ASCII paths.
int postings(const QString& path) {
  QFile input(path);
  if (!input.open(QIODevice::ReadOnly)) {
    return 1;
  }
  QElapsedTimer timer;
  timer.start();
  std::array<QVector<int>, 128> lists;
  QVector<Record> records;
  while (!input.atEnd()) {
    const QString id = QString::fromUtf8(input.readLine()).trimmed();
    const auto number = static_cast<int>(records.size());
    records.append({.id = id, .fields = {{"name", id.section('/', -1)}, {"path", id}}, .file = true});
    std::array<bool, 128> seen{};
    for (const auto c : id) {
      const auto code = c.toCaseFolded().unicode();
      if (code < seen.size() && !seen[code]) {
        lists[code].append(number);
        seen[code] = true;
      }
    }
  }
  qint64 bytes = 0;
  for (const auto& list : lists) {
    bytes += list.capacity() * sizeof(int);
  }
  std::cout << "postings_bytes=" << bytes << " ingestion_ms=" << timer.elapsed() << '\n';
  Index full;
  full.replace("files", records);
  for (const QString& query : {"d", "document", "lambda audit", "lambda 499992", "zzzzzz"}) {
    const auto expected = full.search(query, {.profile = Profile::Path});
    timer.restart();
    const QVector<int>* shortest = nullptr;
    for (const auto c : query) {
      if (!c.isSpace() && (!shortest || lists[c.unicode()].size() < shortest->size())) {
        shortest = &lists[c.unicode()];
      }
    }
    QVector<Record> subset;
    subset.reserve(shortest->size());
    for (const int number : *shortest) {
      subset.append(records[number]);
    }
    Index narrowed;
    narrowed.replace("files", std::move(subset));
    const auto actual = narrowed.search(query, {.profile = Profile::Path});
    std::cout << query.toStdString() << " candidates=" << shortest->size() << " query_ms=" << timer.elapsed() << '\n';
    if (!std::ranges::equal(expected, actual,
                            [](const Result& a, const Result& b) { return a.id == b.id && a.score == b.score; })) {
      return 2;
    }
  }
  return 0;
}

void relevance() {
  Index index;
  for (const QString& id :
       {"holonight-files", "holonight-files-service", "holonight-file-browser", "holonight-profile",
        "holonight-config/files", "src/finder-match.txt", "src/finder-match.cpp",
        "src/finder-model-audit-tool-chain-handler.cpp", "image-service.md", "image-service.cpp", "image-service.ts",
        "image-service.md.cpp", "image-service-docs.md", "image-service-test.ts"}) {
    index.append("files",
                 {{.id = id, .fields = {{"name", id.section('/', -1)}, {"path", id}}, .file = id.contains(u'.')}});
  }
  for (const QString& query : {"hol fil", "fil hol", "finder-match", "image service md", "image service cpp",
                               "image service ts", "image service .md", "im", "fi"}) {
    const auto hits = index.search(query, {.profile = Profile::Path});
    std::cout << query.toStdString();
    for (const auto& hit : hits) {
      std::cout << " " << hit.id.toStdString() << "=" << hit.score;
    }
    std::cout << '\n';
  }
  for (int count : {30, 100, 200}) {
    QVector<Record> records{{"open",
                             {{"name", "Open Folder", 30},
                              {"alias", "browse", 20},
                              {"description", "Select a directory"},
                              {"id", "files.open"}}},
                            {"editor",
                             {{"name", "Image Editor", 30},
                              {"alias", "paint", 20},
                              {"description", "Open image files"},
                              {"id", "org.holonight.Images"}}},
                            {"shortcut", {{"name", "Switch workspace", 30}, {"alias", "Super+Shift", 20}}}};
    while (records.size() < count) {
      const QString id = QString::number(records.size());
      records.append({id,
                      {{"name", "Open recent project " + id, 30},
                       {"alias", "recent", 20},
                       {"description", "Browse files in this directory"},
                       {"id", "files.recent." + id}}});
    }
    QElapsedTimer timer;
    timer.start();
    index.replace("small", std::move(records));
    const auto build = timer.nsecsElapsed();
    for (const QString& query : {"open", "browse", "paint", "shft sper", "shfit spuer"}) {
      QVector<qint64> samples;
      QVector<Result> hits;
      for (int i = 0; i < 100; ++i) {
        timer.restart();
        hits = index.search(query, {.source = "small", .adjacentSwaps = true});
        samples.append(timer.nsecsElapsed());
      }
      std::ranges::sort(samples);
      std::cout << count << " " << query.toStdString() << " build_us=" << build / 1000
                << " p95_us=" << samples[94] / 1000
                << " first=" << (hits.isEmpty() ? "-" : hits.first().id.toStdString()) << '\n';
    }
  }
}
}  // namespace

int main(int argc, char** argv) {
  const std::span<char*> arguments(argv, static_cast<size_t>(argc));
  if (argc == 3 && QByteArray(arguments[1]) == "--postings") {
    return postings(QString::fromLocal8Bit(arguments[2]));
  }
  if (argc > 1 && QByteArray(arguments[1]) == "--relevance") {
    relevance();
    return 0;
  }
  const int count = argc > 1 ? QByteArray(arguments[1]).toInt() : 2'000'000;
  const QString listPath = argc > 2 ? QString::fromLocal8Bit(arguments[2]) : QString{};
  QFile list(listPath);
  if (!listPath.isEmpty() && !list.open(QIODevice::WriteOnly | QIODevice::Text)) {
    return 1;
  }
  QTextStream stream(&list);
  Index index;
  QElapsedTimer timer;
  timer.start();
  constexpr int batchSize = 4096;
  QVector<Record> batch;
  batch.reserve(batchSize);
  for (int i = 0; i < count; ++i) {
    const QString folder = QStringLiteral("home/projects/repository-%1/module-%2/").arg(i / 400).arg((i / 40) % 10);
    const QString name = i % 251 == 0 ? QStringLiteral("lambda-audit-%1.cpp").arg(i)
                                      : QStringLiteral("document-%1-%2.cpp").arg(i % 997).arg(i);
    const QString path = folder + name;
    if (list.isOpen()) {
      stream << path << '\n';
    }
    batch.append({
        .id = path,
        .fields = {{.name = "name", .text = name, .weight = 0}, {.name = "path", .text = path, .weight = 0}},
        .boost = 0,
        .file = true,
    });
    if (batch.size() == batchSize) {
      index.append("files", std::move(batch));
      batch.clear();
      batch.reserve(batchSize);
    }
  }
  index.append("files", std::move(batch));
  stream.flush();
  std::cout << "records=" << index.size() << " index_ms=" << timer.elapsed() << '\n';
  QFile status(QStringLiteral("/proc/self/status"));
  if (status.open(QIODevice::ReadOnly)) {
    for (const QByteArray& line : status.readAll().split('\n')) {
      if (line.startsWith("VmRSS:") || line.startsWith("VmHWM:")) {
        std::cout << line.constData() << '\n';
      }
    }
  }
  for (const QString& query : {
           QStringLiteral("lambda"),
           QStringLiteral("lambda audit"),
           QStringLiteral("audit lambda"),
           QStringLiteral("document 42"),
           QStringLiteral("d"),
           QStringLiteral("document"),
           QStringLiteral("lambda 499992"),
           QStringLiteral("zzzzzz"),
       }) {
    QVector<qint64> durations;
    for (int sample = 0; sample < 20; ++sample) {
      timer.restart();
      const auto hits = index.search(query, {.limit = 80, .profile = Profile::Path});
      durations.append(timer.nsecsElapsed() / 1'000'000);
      if (sample == 0) {
        std::cout << "query=" << query.toStdString() << " hits=" << hits.size() << ' ';
      }
    }
    std::ranges::sort(durations);
    std::cout << "p50_ms=" << durations[durations.size() / 2] << " p95_ms=" << durations[18] << '\n';
  }
  // Measure the complete no-hit fallback separately from ordinary path search.
  for (const QString& query : {"lambad audit", "documetn"}) {
    QVector<qint64> samples;
    for (int i = 0; i < 20; ++i) {
      timer.restart();
      auto hits = index.search(query, {.profile = Profile::Path});
      if (hits.isEmpty()) {
        hits = index.search(query, {.profile = Profile::Path, .adjacentSwaps = true});
      }
      if (hits.isEmpty()) {
        return 3;
      }
      samples.append(timer.nsecsElapsed() / 1000000);
    }
    std::ranges::sort(samples);
    std::cout << "recovery=" << query.toStdString() << " p95_ms=" << samples[18] << '\n';
  }
  std::atomic_bool cancelled = false;
  auto pending = std::async(std::launch::async, [&] {
    return index.search("document", {.profile = Profile::Path, .cancelled = &cancelled});
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(2));
  timer.restart();
  cancelled.store(true);
  const auto hits = pending.get();
  std::cout << "cancel_us=" << timer.nsecsElapsed() / 1000 << " hits=" << hits.size() << '\n';
  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
  std::cout << "peak_kib=" << usage.ru_maxrss << " cpu_ms="
            << (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000 +
                   (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000
            << '\n';
}
