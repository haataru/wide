# Sequential reads and range scans

An initialized `SstableReader` can create independent forward-only cursors.
The `scan(lower, upper)` bounds are optional byte strings, ordered exactly as
SSTable keys are ordered. The lower bound is inclusive, the upper bound
exclusive; absent bounds mean unbounded. Equal or reversed bounds yield
an empty cursor. `scan()` covers the entire table.

Each cursor provides `next(callback)`. Its callback receives an
`std::expected<std::optional<SstableRecord>, std::error_code>`: a record
(key, value and timestamp, owned by the recipient), an empty optional
at EOF, or an error. EOF is sticky; I/O failures are sticky and never
reported as successful exhaustion. The non-empty callback may run inline,
including when a record is already buffered. Request another record only
after the previous completion; a concurrent call returns
`operation_in_progress` without affecting the active request. Keep all
operations on the owning event loop's thread and do not recursively chain
an unbounded number of immediate callbacks.

A cursor keeps its initialized reader alive, including the immutable
index and the file descriptor. It retains a single 4096-byte data buffer;
no eager list of rows, prefetch queue or copy of the index is allocated.
Only one read is outstanding per cursor. Dropping the cursor without a
request outstanding releases it; an outstanding request keeps the cursor
alive through its callback. `cancel()` terminates the cursor; an already
submitted read drains normally, but its completion reports
`operation_canceled` rather than returning a record. Subsequent requests
also report cancellation. Keep the event loop alive and pump it until
outstanding callbacks complete. Readers are initialized once and are
otherwise immutable. Independent cursors and point lookups can interleave.

The cursor first binary-searches the shared index for a block that might
contain the lower key; on the first block it binary-searches the existing
record-offset array for the first key not less than the lower bound.
It traverses that block in record order, then reads succeeding blocks
only on demand. A block whose indexed first key is already at or beyond
the upper bound need not be read. Bloom filters are not used in scans.
This needs at most one read per visited block (including the initial
candidate block), with constant additional cursor storage independent of
range size. V1 and legacy table bytes remain unchanged.

## Example

After a successful reader `init()`:

```cpp
auto result = reader->scan("customer:100", "customer:200");
if (!result) {
    // Reader has not been successfully initialized.
    return;
}
auto cursor = *result;
for (;;) {
    using namespace widedb::storage;
    std::optional<ScanResult> next;
    cursor->next([&](ScanResult r) { next = std::move(r); });
    while (!next) loop.run_once();
    if (!*next) {
        // Handle next->error().
        break;
    }
    if (!**next) break; // EOF
    const auto& row = ***next;
    // Consume row.key, row.value, row.timestamp.
}
```

In an event-driven application the caller instead requests the next item
when it has finished consuming the previous item, yielding to its event
loop as needed. The returned record is independent of cursor storage.
