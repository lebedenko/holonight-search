#include "../src/search_detail.h"

#include <barrier>
#include <future>
#include <gtest/gtest.h>
#include <holonight/search/index.h>
#include <limits>
#include <stdexcept>

using namespace HolonightSearch;

namespace {
Record path(const QString& value, int boost = 0) {
  const QString name = value.mid(value.lastIndexOf(u'/') + 1);
  return {
      .id = value,
      .fields = {{.name = "name", .text = name, .weight = 0}, {.name = "path", .text = value, .weight = 0}},
      .boost = boost,
  };
}
}  // namespace

TEST(SearchIndex, UnorderedTermsFindFilenameAndAncestor) {
  Index index;
  index.replace("files", {path("src/lambda/audit.cpp"), path("src/audit/lambda.cpp"), path("notes/lambda.txt")});
  for (const QString& query : {"lambda", "lambda func", "lambda audit", "audit lambda"}) {
    if (query == "lambda func") {
      index.append("files", {path("src/lambda/functions.cpp")});
    }
    const auto hits = index.search(query, {.profile = Profile::Path});
    ASSERT_FALSE(hits.isEmpty()) << query.toStdString();
    EXPECT_TRUE(hits.first().id.contains("lambda") || hits.first().id.contains("functions"));
  }
  const auto forward = index.search("lambda audit", {.profile = Profile::Path});
  const auto reverse = index.search("audit lambda", {.profile = Profile::Path});
  ASSERT_EQ(forward.size(), 2);
  ASSERT_EQ(reverse.size(), 2);
  EXPECT_EQ(forward.first().id, reverse.first().id);
}

TEST(SearchIndex, PathProfilePrefersFilenameAndReturnsFieldHighlights) {
  Index index;
  index.replace("files", {path("lambda/archive.cpp"), path("docs/lambda.cpp")});
  const auto hits = index.search("lambda", {.profile = Profile::Path});
  ASSERT_EQ(hits.size(), 2);
  EXPECT_EQ(hits.first().id, "docs/lambda.cpp");
  ASSERT_EQ(hits.first().highlights.size(), 1);
  EXPECT_EQ(hits.first().highlights.first().field, "name");
  EXPECT_EQ(hits.first().highlights.first().positions, (QVector<int>{0, 1, 2, 3, 4, 5}));
}

TEST(SearchIndex, FuzzyCharactersPreferConsecutiveAndBoundaryMatches) {
  Index index;
  index.replace("launcher",
                {
                    {.id = "split", .fields = {{.name = "title", .text = "lxxxmxxbxxd", .weight = 0}}, .boost = 0},
                    {.id = "compact", .fields = {{.name = "title", .text = "lambda", .weight = 0}}, .boost = 0},
                });
  const auto hits = index.search("lmbd");
  ASSERT_EQ(hits.size(), 2);
  EXPECT_EQ(hits.first().id, "compact");
  EXPECT_EQ(hits.first().highlights.first().positions, (QVector<int>{0, 2, 3, 4}));
}

TEST(SearchIndex, SmartCaseAndCrossFieldTermsWorkForNonPathSources) {
  Index index;
  index.replace("launcher", {
                                {
                                    .id = "editor",
                                    .fields =
                                        {
                                            {.name = "title", .text = "Lambda Editor", .weight = 20},
                                            {.name = "category", .text = "Development", .weight = 5},
                                        },
                                    .boost = 3,
                                },
                            });
  index.replace("packages", {
                                {
                                    .id = "pkg-1",
                                    .fields =
                                        {
                                            {.name = "name", .text = "lambda-tools", .weight = 20},
                                            {.name = "summary", .text = "Audit utilities", .weight = 5},
                                        },
                                    .boost = 0,
                                },
                            });
  EXPECT_EQ(index.search("lambda audit").first().source, "packages");
  EXPECT_TRUE(index.search("audit", {.source = "launcher"}).isEmpty());
  EXPECT_EQ(index.search("audit", {.source = "packages"}).first().id, "pkg-1");
  EXPECT_EQ(index.search("Lambda audit").size(), 0);
  EXPECT_EQ(index.search("Lambda Editor").first().id, "editor");
}

TEST(SearchIndex, ReplacementRemovalAndCancellationAreCoherent) {
  Index index;
  index.replace("files", {path("old.txt")});
  index.append("files", {path("new.txt")});
  EXPECT_EQ(index.size(), 2);
  index.replace("files", {path("fresh.txt")});
  EXPECT_TRUE(index.search("old").isEmpty());
  EXPECT_EQ(index.search("fresh").first().id, "fresh.txt");
  std::atomic_bool cancelled{true};
  EXPECT_TRUE(index.search("fresh", {.cancelled = &cancelled}).isEmpty());
  index.remove("files");
  EXPECT_EQ(index.size(), 0);
}

TEST(SearchIndex, BoundedResultsRespectBoostAndStableIds) {
  Index index;
  index.replace("packages", {
                                {.id = "a", .fields = {{.name = "name", .text = "lambda", .weight = 0}}, .boost = 0},
                                {.id = "b", .fields = {{.name = "name", .text = "lambda", .weight = 0}}, .boost = 10},
                            });
  const auto hits = index.search("lambda", {.limit = 1});
  ASSERT_EQ(hits.size(), 1);
  EXPECT_EQ(hits.first().id, "b");
}

TEST(SearchIndex, FieldSelectionIsIndependentOfOrder) {
  Index index;
  for (const int weight : {100, 0}) {
    Record record = path("ab");
    record.fields[1].weight = weight;
    for (int order = 0; order < 2; ++order) {
      index.replace("files", {record});
      const auto hits = index.search("ab", {.profile = Profile::Path});
      ASSERT_EQ(hits.size(), 1);
      EXPECT_EQ(hits.first().score, weight == 100 ? 156 : 116);
      EXPECT_EQ(hits.first().highlights.first().field, weight == 100 ? "path" : "name");
      std::ranges::reverse(record.fields);
    }
  }
  Record tied{
      .id = "ties",
      .fields =
          {
              {.name = "z", .text = "ab", .weight = 0},
              {.name = "a", .text = "_ab", .weight = 1},
              {.name = "a", .text = "ab", .weight = 0},
          },
  };
  for (int order = 0; order < 2; ++order) {
    index.replace("files", {tied});
    const auto hits = index.search("ab");
    ASSERT_EQ(hits.size(), 1);
    EXPECT_EQ(hits.first().highlights.first().field, "a");
    EXPECT_EQ(hits.first().highlights.first().positions, (QVector<int>{0, 1}));
    std::ranges::reverse(tied.fields);
  }
}

TEST(SearchIndex, FullScoresDetermineOrderBeforeClamping) {
  constexpr int high = std::numeric_limits<int>::max();
  constexpr int low = std::numeric_limits<int>::min();
  Index index;
  index.replace("b", {
                         {.id = "a", .fields = {{.name = "name", .text = "a", .weight = high}}, .boost = high - 1},
                         {.id = "z", .fields = {{.name = "name", .text = "a", .weight = high}}, .boost = high},
                         {.id = "b", .fields = {{.name = "name", .text = "a", .weight = low}}, .boost = low},
                         {.id = "c", .fields = {{.name = "name", .text = "a", .weight = low}}, .boost = low + 1},
                         {.id = "min", .fields = {{.name = "name", .text = "a", .weight = low + 1}}, .boost = -57},
                     });
  index.replace("a", {{.id = "z", .fields = {{.name = "name", .text = "a", .weight = high}}, .boost = high}});
  const auto hits = index.search("a a");
  ASSERT_EQ(hits.size(), 6);
  EXPECT_EQ(hits[0].source, "a");
  EXPECT_EQ(hits[1].id, "z");
  EXPECT_EQ(hits[2].id, "a");
  EXPECT_EQ(hits[3].id, "min");
  EXPECT_EQ(hits[4].id, "c");
  EXPECT_EQ(hits[5].id, "b");
  for (int i = 0; i < 6; ++i) {
    EXPECT_EQ(hits[i].score, i < 3 ? high : low);
  }
  EXPECT_EQ(index.search("a a", {.limit = 2}).last().id, "z");
  index.replace("b", {{.id = "min", .fields = {{.name = "title", .text = "a", .weight = low + 1}}, .boost = -29}});
  EXPECT_EQ(index.search("a", {.source = "b"}).first().score, low);
}

TEST(SearchIndex, LaterBoundaryBeatsFirstContiguousOccurrence) {
  Index index;
  index.replace("files", {path("ab_aB")});
  const auto hits = index.search("ab");
  ASSERT_EQ(hits.size(), 1);
  EXPECT_EQ(hits.first().score, 65);
  EXPECT_EQ(hits.first().highlights.first().positions, (QVector<int>{3, 4}));
}

TEST(SearchIndex, ShortcutAgreesWithFullMatcher) {
  QVector<QString> inputs{QString{}};
  qsizetype first = 0;
  for (int length = 1; length <= 5; ++length) {
    const qsizetype end = inputs.size();
    for (qsizetype i = first; i < end; ++i) {
      const QString prefix = inputs[i];
      for (const QChar character : QStringLiteral("aAb_")) {
        inputs.append(prefix + character);
      }
    }
    first = end;
  }
  inputs.append(QString::fromUtf8("😀ab_aB"));
  for (const QString& input : std::as_const(inputs)) {
    const QString folded = input.toCaseFolded();
    for (const QString& term : {"a", "b", "aa", "ab", "aba", "a_b", "aB", "Ab", "AA"}) {
      const QString& haystack = term == term.toLower() ? folded : input;
      const auto full = Detail::matchTerm(term, input, haystack, true, {}, false);
      const auto fast = Detail::matchTerm(term, input, haystack, true, {});
      ASSERT_EQ(fast.score, full.score) << input.toStdString() << ' ' << term.toStdString();
      ASSERT_EQ(fast.positions, full.positions) << input.toStdString() << ' ' << term.toStdString();
      ASSERT_EQ(Detail::matchTerm(term, input, haystack, false, {}).score, full.score);
    }
  }
}

TEST(SearchIndex, BatchLayoutsProduceIdenticalRankingsAndHighlights) {
  QVector<Record> records;
  for (int i = 0; i < 32768; ++i) {
    auto record = path(i % 3 == 0 ? "ab_aB" : "ab.txt", i % 17);
    record.id = QString::number(i);
    records.append(std::move(record));
  }
  Index single;
  single.replace("files", records);
  const auto expected = single.search("ab");
  ASSERT_EQ(expected.size(), 80);
  for (const int first : {2048, 1}) {
    Index split;
    split.append("files", records.first(first));
    const int step = first == 1 ? 11000 : first;
    for (int i = first; i < records.size(); i += step) {
      split.append("files", records.sliced(i, std::min<qsizetype>(step, records.size() - i)));
    }
    const auto actual = split.search("ab");
    ASSERT_EQ(actual.size(), expected.size());
    for (qsizetype i = 0; i < actual.size(); ++i) {
      EXPECT_EQ(actual[i].id, expected[i].id);
      EXPECT_EQ(actual[i].score, expected[i].score);
      EXPECT_EQ(actual[i].highlights.first().field, expected[i].highlights.first().field);
      EXPECT_EQ(actual[i].highlights.first().positions, expected[i].highlights.first().positions);
    }
  }
}

TEST(SearchIndex, ConcurrentPublicationKeepsSnapshotsCoherent) {
  Index index;
  std::barrier start(2);
  std::jthread writer([&] {
    start.arrive_and_wait();
    for (int i = 0; i < 300; ++i) {
      index.replace("files", {path("ab_aB"), path("ab")});
      index.remove("files");
    }
  });
  start.arrive_and_wait();
  for (int i = 0; i < 300; ++i) {
    const auto hits = index.search("ab");
    if (!hits.isEmpty()) {
      ASSERT_EQ(hits.size(), 2);
      EXPECT_EQ(hits.first().score, 65);
      EXPECT_EQ(hits.first().highlights.first().positions, (QVector<int>{3, 4}));
    }
  }
}

TEST(SearchIndex, CancellationDuringMatchingDiscardsResults) {
  Index index;
  index.replace("files", {path(QString(100000, u'a')), path("a")});
  std::atomic_bool cancelled{false};
  std::promise<void> started;
  auto ready = started.get_future();
  auto search = std::async(std::launch::async, [&] {
    started.set_value();
    return index.search(QString(2000, u'a'), {.cancelled = &cancelled});
  });
  ready.wait();
  const auto status = search.wait_for(std::chrono::milliseconds(10));
  cancelled.store(true);
  EXPECT_EQ(status, std::future_status::timeout);
  EXPECT_TRUE(search.get().isEmpty());
}

TEST(SearchIndex, WorkerFailureStopsAndJoinsPeersBeforeRethrow) {
  std::barrier start(3);
  std::atomic_int finished{0};
  auto work = [&](int worker, const Detail::Cancellation& cancellation) {
    start.arrive_and_wait();
    if (worker == 1) {
      throw std::runtime_error("worker failure");
    }
    while (!cancellation.requested()) {
      std::this_thread::yield();
    }
    ++finished;
  };
  EXPECT_THROW(Detail::runWorkers(3, nullptr, work), std::runtime_error);
  EXPECT_EQ(finished.load(), 2);
}

TEST(SearchIndex, BasenamePrefixesAndFileSuffixes) {
  Index index;
  index.replace("directories",
                {path("holonight-files"), path("holonight-file-browser"), path("holonight-files-service"),
                 path("holonight-profile"), path("holonight-config/files")});
  for (const QString& query : {"hol fil", "fil hol"}) {
    const auto hits = index.search(query, {.profile = Profile::Path});
    ASSERT_EQ(hits.size(), 5);
    EXPECT_EQ(hits.first().id, "holonight-files");
    EXPECT_GT(hits.first().score, hits.at(1).score);
  }
  QVector<Record> files;
  for (const QString& name :
       {"image-service.md", "image-service.cpp", "image-service.ts", "image-service.md.cpp", "image-service-docs.md",
        "image-service-test.ts", "src/finder-match.txt", "src/finder-model-audit-tool-chain-handler.cpp"}) {
    auto record = path(name);
    record.file = true;
    files.append(std::move(record));
  }
  index.replace("files", std::move(files));
  for (const QString& suffix : {"md", "cpp", "ts"}) {
    for (const QString& prefix : {"", "."}) {
      const auto hits = index.search("image service " + prefix + suffix, {.profile = Profile::Path});
      ASSERT_FALSE(hits.isEmpty());
      EXPECT_EQ(hits.first().id, "image-service." + suffix);
    }
  }
  const auto finder = index.search("finder-match", {.profile = Profile::Path});
  ASSERT_EQ(finder.size(), 2);
  EXPECT_EQ(finder.first().id, "src/finder-match.txt");
  EXPECT_EQ(finder.last().id, "src/finder-model-audit-tool-chain-handler.cpp");
  index.replace("directories", {path("image-service.md")});
  for (const QString& query : {"md", ".md"}) {
    const auto hits = index.search(query, {.profile = Profile::Path});
    ASSERT_GE(hits.size(), 2);
    EXPECT_EQ(hits.first().source, "files");
    EXPECT_EQ(hits.first().id, "image-service.md");
  }
}

TEST(SearchIndex, WeightedCommandsAndApplicationsCanKeepInputOrder) {
  Index index;
  index.replace("palette", {{"copy", {{"name", "Copy path", 40}, {"description", "Open clipboard"}}},
                            {"open", {{"name", "Open folder", 40}, {"alias", "browse", 20}, {"id", "files.open"}}}});
  index.append("palette", {{"recent", {{"name", "Recent", 40}, {"alias", "open", 20}}}});
  const auto ranked = index.search("open");
  ASSERT_EQ(ranked.size(), 3);
  EXPECT_EQ(ranked[0].id, "open");
  EXPECT_EQ(ranked[1].id, "recent");
  const auto filtered = index.search("open", {.limit = 2, .order = Order::Input});
  ASSERT_EQ(filtered.size(), 2);
  EXPECT_EQ(filtered[0].id, "copy");
  EXPECT_EQ(filtered[1].id, "open");
  EXPECT_EQ(index.search("browse files").first().id, "open");
  index.replace("applications",
                {{"viewer", {{"name", "Image Viewer", 40}, {"description", "Edit photos"}}},
                 {"editor", {{"name", "Photo Editor", 40}, {"alias", "paint", 20}, {"id", "org.holonight.Images"}}}});
  EXPECT_EQ(index.search("photo edit").first().id, "editor");
  EXPECT_EQ(index.search("paint images").first().id, "editor");
}

TEST(SearchIndex, RecentSelectionsBoostBeforeLimitingAndDecay) {
  Index index;
  index.replace("directories", {path("holonight-files"), path("holonight-file-browser")});
  constexpr qint64 week = 604800000;
  const QVector<Selection> history(2, {"directories", "holonight-file-browser", "hol  fil", week});
  const auto recent = selectionBoosts(history, "fil hol", week);
  const auto related = selectionBoosts(history, "file hol", week);
  const auto other = selectionBoosts(history, "browser", week);
  EXPECT_GT(recent["directories"].value("holonight-file-browser"),
            related["directories"].value("holonight-file-browser"));
  EXPECT_GT(related["directories"].value("holonight-file-browser"),
            other["directories"].value("holonight-file-browser"));
  EXPECT_EQ(selectionBoosts(history, "fil hol", week * 5).size(), 0);
  EXPECT_NE(normalizedQuery("Hol fil"), normalizedQuery("hol fil"));
  Options options{.limit = 1, .profile = Profile::Path, .boosts = std::make_shared<const Boosts>(recent)};
  EXPECT_EQ(index.search("fil hol", options).first().id, "holonight-file-browser");
  index.replace("files", {path("holonight-file-browser"), path("holonight-files")});
  options.source = "files";
  EXPECT_EQ(index.search("fil hol", options).first().id, "holonight-files");
  options.source = "directories";
  index.append("directories", {path("hol-fil")});
  EXPECT_EQ(index.search("fil hol", options).first().id, "hol-fil");
}

TEST(SearchIndex, AdjacentSwapsOnlyRecoverFailedTerms) {
  Index index;
  index.replace("keys", {{"binding", {{"name", "Super+Shift"}}}, {"literal", {{"name", "spuer shfit"}}}});
  const Options recovery{.adjacentSwaps = true};
  EXPECT_EQ(index.search("shfit spuer").size(), 1);
  const auto hits = index.search("shfit spuer", recovery);
  ASSERT_EQ(hits.size(), 2);
  EXPECT_EQ(hits.first().id, "literal");
  EXPECT_EQ(hits.last().highlights.first().positions, (QVector<int>{6, 7, 8, 9, 10, 0, 1, 2, 3, 4}));
  index.replace("keys", {{"binding", {{"name", "Super+Shift"}}}});
  EXPECT_EQ(index.search("shft sper", recovery).first().id, "binding");
  EXPECT_TRUE(index.search("suepR", recovery).isEmpty());
  EXPECT_TRUE(index.search("supe", recovery).size() > 0);
  EXPECT_TRUE(index.search("suepr", recovery).size() > 0);
  EXPECT_TRUE(index.search("usp", recovery).isEmpty());
  EXPECT_TRUE(index.search("suepr shitf", recovery).size() > 0);
  EXPECT_TRUE(index.search("suepr sfhti", recovery).isEmpty());
}
