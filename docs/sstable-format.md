# SSTable format, version 1

This is a file-format version, not an SDK release number. Offsets below
are in bytes. Integers are unsigned and little-endian; strings are raw,
length-delimited bytes, not NUL-terminated. The current implementation
supports little-endian hosts. Callers must supply distinct keys in ascending
lexicographic byte order. The writer copies each key and value in `add()`.

## Data blocks

The file consists of zero or more consecutive 4096-byte data blocks,
starting at offset 0, followed by one aligned footer. Each data block is:

| Offset | Contents |
| --- | --- |
| 0 | Entry count `N: u32` |
| 4 | `N` records in key order |
| After the last record | Unused padding up to the restart array |
| `4092 - 2*N` | `N` block-relative `u16` record offsets, in record order |
| 4092 | Restart count `N: u32` |

A record is `key_size: u32, key[key_size], value_size: u32, value[value_size], timestamp: u64`.
The timestamp is caller-supplied, not interpreted for ordering or lookup.
A record never spans blocks: for a single record the combined key/value
length cannot exceed 4070 bytes. V1 writers zero the padding; readers must
ignore it (historical writers did not initialize this gap).

## Footer

The final four bytes of the file are the payload length `P: u32`, excluding
both padding and the length itself. The footer occupies `ceil((P+4)/4096)`
pages: zero padding first, then the payload, then `P`. An empty table has
no data blocks and an empty index; its footer is still present.

| Payload field | Encoding |
| --- | --- |
| Index length | Number of data blocks, `u32` |
| One index entry per block | First key length `u32`, first key bytes, absolute data-block offset `u64` |
| Filter | Byte length `u32`, then that many Bloom filter bytes |
| Format tag | Bytes `57 49 44 45` (ASCII WIDE), then version `01 00 00 00` |

The writer currently emits 1250 filter bytes. V1 uses six probes, with
`h = XXH32(key, seed=0xBC9F1D34)` and fixed `delta = rotr32(h,17)`.
For each probe, `b = h % (8 * filter_bytes)`, set bit `b % 8` of byte
`b / 8`, then add `delta` to `h` modulo 2³². A hit is only a hint; the
reader still compares the full key. Neither the filter nor the format
tag is an integrity checksum.

### Compatibility

The unversioned little-endian format at commit `42527f5` has the same
layout but ends its payload immediately after the filter. V1 readers
accept that layout as legacy; writers only emit the tagged V1 layout.
A valid tag with an unknown version is reported as unsupported. Legacy
readers did not check trailing payload bytes; do not rely on them to
reject future formats. V1 does not repair incomplete files or promise
to validate every byte of arbitrary input.

## What successful finish means

Constructing a builder opens the supplied path directly and truncates it
if it exists. `add()` buffers records in memory. Call `finish(callback)`
once, then drive the event loop until the callback fires. The batch owns
its file and buffers while I/O is outstanding; the event loop must remain
alive. Do not call `add()` or `finish()` again on that builder.

A successful callback means **all** data and footer writes completed at
their full lengths and the subsequent file `fsync` completed successfully.
On the first write error or short completion, no further writes are issued;
already submitted writes drain, and the callback reports failure once.
A failed sync also reports failure. The path may contain an incomplete or
uncommitted table on failure or interruption. Discard it rather than
treating its existence as success. Closing a descriptor is not a substitute
for waiting for the callback.

This is a file-content guarantee under the filesystem and device's sync
contract, not atomic replacement, persistence of a new directory entry,
or protection against faulty hardware. For crash-safe replacement on a
supporting local filesystem, the application writes a unique temporary
file in the **same directory**, waits for successful `finish`, atomically
renames it to the destination and checks `fsync` of the parent directory.
Do not hand the old destination path directly to the builder for that use
case. Readers should only open published, complete tables.
