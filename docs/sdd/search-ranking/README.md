# Search ranking and selection preferences

Path ranking adds 8 points for a basename word prefix in a multi-term query
and another 20 for a complete word. A file's exact final extension adds 32
points, doubled with a leading dot. The general profile retains the original
gap and boundary rules. A combined character mask rejects impossible records.
The scoring shortcut uses a prefix only when subsequent query characters can
earn no additional boundary bonuses. An upper bound skips fields that cannot
beat the current winner. Finalists use the ordinary matcher for positions.

An input-order query walks batches in source order and stops at its limit.
Ranked queries combine the record scores with the immutable per-source boost
map before limiting. The consumer supplies selection events. A recent choice
earns 2 points across queries, 6 for related prefixes or 12 for a repeated
query. Whitespace and term order are normalized under smart case. Points halve
weekly, expire after four weeks and saturate at 32 per destination.

One adjacent letter swap can recover each failed term of 4–64 UTF-16 units.
The upper bound limits allocation for pasted text. The penalty is 48 points.
Ordinary matches across all fields take precedence. Files keeps this option
off because common misses exceed its latency budget.

Run the provider CTest suite, installed consumer and the Release benchmark
modes documented in the README. Relevance fixtures cover both term orders,
suffixes, ancestor matches, command and application fields, and shortcuts.
