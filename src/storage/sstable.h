#pragma once

#include "common/types.h"
#include "io/async_file.h"
#include "io/io_buffer.h"
#include "storage/bloom_filter.h"
#include <string_view>
#include <span>
#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <expected>
#include <system_error>
#include <optional>

namespace widedb::storage {

using widedb::common::Slice;
using widedb::common::Timestamp;

enum class StorageError {
    kOk = 0,
    kNotFound,
    kCorruption,
    kChecksumMismatch,
    kIoError,
    kValueTooLarge,
    kUnsupportedFormat
};

const std::error_category& storage_error_category();
auto make_error_code(StorageError e) -> std::error_code;

using EmptyCallback = std::function<void(std::expected<void, std::error_code>)>;

using SstableGetCallback = std::function<void(std::optional<std::vector<uint8_t>>)>;

class SstableBuilder : public std::enable_shared_from_this<SstableBuilder> {
public:
    SstableBuilder(widedb::io::EventLoop* loop, const std::string& filepath);
    auto add(Slice key, Slice value, Timestamp ts) -> std::expected<void, std::error_code>;
    void finish(EmptyCallback cb);

private:
    widedb::io::EventLoop* loop_;
    std::string filepath_;
    std::unique_ptr<widedb::io::AsyncFile> file_;
    BloomFilter filter_;
    
    struct Entry {
        std::string key;
        std::vector<uint8_t> value;
        Timestamp ts;
    };
    std::vector<Entry> current_block_entries_;
    size_t current_block_size_ = 0;
    
    struct IndexEntry {
        std::string first_key;
        uint64_t offset;
    };
    std::vector<IndexEntry> index_;
    uint64_t current_offset_ = 0;
    
    // Asynchronous writing state
    std::vector<std::shared_ptr<widedb::io::IoBuffer>> pending_writes_;
    bool finish_called_ = false;
    
    void flush_data_block();
};

struct SstableRecord {
    std::string key;
    std::vector<uint8_t> value;
    Timestamp timestamp;
};

using ScanResult = std::expected<std::optional<SstableRecord>, std::error_code>;
using ScanCallback = std::function<void(ScanResult)>;

class SstableCursor;

class SstableReader : public std::enable_shared_from_this<SstableReader> {
public:
    SstableReader(widedb::io::EventLoop* loop, const std::string& filepath);
    void init(EmptyCallback cb);
    void get(Slice key, SstableGetCallback cb);
    auto scan(std::optional<std::string> lower = std::nullopt,
              std::optional<std::string> upper = std::nullopt)
        -> std::expected<std::shared_ptr<SstableCursor>, std::error_code>;

private:
    friend class SstableCursor;
    bool init_called_ = false;
    bool initialized_ = false;
    widedb::io::EventLoop* loop_;
    std::string filepath_;
    std::shared_ptr<widedb::io::AsyncFile> file_;
    BloomFilter filter_;
    
    struct IndexEntry {
        std::string first_key;
        uint64_t offset;
    };
    std::vector<IndexEntry> index_;
};

class SstableCursor : public std::enable_shared_from_this<SstableCursor> {
public:
    // The callback may run before next() returns. Only one request at a time.
    void next(ScanCallback cb);
    void cancel();

private:
    friend class SstableReader;
    SstableCursor(std::shared_ptr<SstableReader> reader,
                  std::optional<std::string> lower, std::optional<std::string> upper);
    void advance();
    void complete(ScanResult result);
    void fail(std::error_code error);
    auto record_key(size_t i) const -> std::string_view;

    std::shared_ptr<SstableReader> reader_;
    std::optional<std::string> lower_;
    std::optional<std::string> upper_;
    widedb::io::IoBuffer buffer_{4096};
    size_t block_ = 0;
    size_t entry_ = 0;
    uint32_t count_ = 0;
    bool loaded_ = false;
    bool done_ = false;
    std::error_code error_;
    ScanCallback callback_;
};

} // namespace widedb::storage
