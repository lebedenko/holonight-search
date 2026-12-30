# HoloNight Search

For current build, test, container acceptance and provider workflows, see [DEVELOPMENT.md](DEVELOPMENT.md).

An in-memory Qt Core fuzzy search library for HoloNight applications. Sources supply stable record IDs and named text fields with explicit weights and boosts. The library does not collect files or control a UI.

```cpp
#include <holonight/search/index.h>

HolonightSearch::Index index;
index.replace("files", {{.id = "1", .fields = {{"name", "lambda.cpp", 100}, {"path", "src/lambda.cpp", 20}}}});
auto hits = index.search("lambda", {.limit = 80, .profile = HolonightSearch::Profile::Path});
```

Build with CMake, install to a prefix, then use `find_package(HolonightSearch CONFIG REQUIRED)` and link `HolonightSearch::Search`. The current syntax is fuzzy matching within whitespace-separated AND terms, with smart case. Other fzf operators are deferred.

`Index::append` publishes immutable batches while a source scans; `replace` swaps a complete source snapshot and `remove` drops it. IDs must be unique within a source. `Options::source` limits a query to one source, which can represent Files' directory or file kind.

For each term, search adds the field weight to the fuzzy match score. The Path profile adds 60 points to a field named `name`. For multi-term queries, basename word prefixes receive a small bonus, with extra credit for a complete word. Set `Record::file` for files to reward an exact final extension. A leading dot gives the extension more weight. The highest-scoring field supplies the term's score and UTF-16 highlights. Ties favor the lexicographically smallest field name, then the earliest sequence of matched positions.

Search adds the record boost once to the sum of the winning term scores. It ranks by the full 64-bit total in descending order, then by source and ID in ascending order. Only the returned `Result::score` is clamped to the range of `int`, so two results with the same displayed score can have different ranks.

To cancel a search, set the atomic flag pointed to by `Options::cancelled` to true. Keep the flag alive until `search()` returns and leave it set once cancellation is requested. A cancelled query returns an empty result.

Use `Order::Input` to filter in source, batch and record order. For optional learning,
pass an immutable `Options::boosts` snapshot. `selectionBoosts` converts consumer-owned
selections to bounded source and ID bonuses. `Options::adjacentSwaps` enables recovery
for failed terms of 4–64 UTF-16 units. Swaps preserve the ordinary character
mask and highlights point at the matched spelling.

Run `holonight_search_benchmark --relevance` for ranking and small collections,
`holonight_search_benchmark 2000000 paths.txt` for scale, or
`holonight_search_benchmark --postings paths.txt` for the experimental comparison.
