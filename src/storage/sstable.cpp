#include "storage/sstable.h"
#include <fcntl.h>
#include <unistd.h>
#include <cstring>
#include <algorithm>
#include <bit>
#include <limits>

namespace widedb::storage {

namespace {
// Existing tables used native-endian integers. V1 freezes the little-endian layout.
static_assert(std::endian::native == std::endian::little);
constexpr char kFormatMagic[] = {'W', 'I', 'D', 'E'};
constexpr uint32_t kFormatVersion = 1;
constexpr size_t kFormatTagSize = sizeof(kFormatMagic) + sizeof(kFormatVersion);

// Each pending completion owns the batch, including its file and buffers. The
// builder can go away as soon as finish() returns.
struct WriteBatch : std::enable_shared_from_this<WriteBatch> {
    std::unique_ptr<io::AsyncFile> file;
    std::vector<std::shared_ptr<io::IoBuffer>> blocks;
    EmptyCallback complete;
    size_t next = 0;
    size_t in_flight = 0;
    std::error_code error;
    bool pumping = false;

    void pump() {
        // AsyncFile can report SQ exhaustion inline.
        if (pumping) return;
        pumping = true;
        while (!error && next < blocks.size() && in_flight < 64) {
            const size_t i = next++;
            ++in_flight;
            file->write(static_cast<uint64_t>(i) * 4096, blocks[i]->span(),
                [self = shared_from_this(), i](int res, uint32_t) {
                    if (!self->error) {
                        if (res < 0) self->error = {-res, std::system_category()};
                        else if (static_cast<size_t>(res) != self->blocks[i]->capacity())
                            self->error = std::make_error_code(std::errc::io_error);
                    }
                    --self->in_flight;
                    self->pump();
                });
        }
        pumping = false;
        if (in_flight != 0) return;
        if (error) {
            if (complete) complete(std::unexpected(error));
            return;
        }
        file->fsync([self = shared_from_this()](int res, uint32_t) {
            if (!self->complete) return;
            if (res < 0) self->complete(std::unexpected(std::error_code(-res, std::system_category())));
            else self->complete({});
        });
    }
};
} // namespace

class StorageErrorCategory : public std::error_category {
public:
    const char* name() const noexcept override { return "storage"; }
    std::string message(int ev) const override {
        switch (static_cast<StorageError>(ev)) {
            case StorageError::kNotFound: return "Not found";
            case StorageError::kCorruption: return "Data corruption";
            case StorageError::kChecksumMismatch: return "Checksum mismatch";
            case StorageError::kIoError: return "IO error";
            case StorageError::kValueTooLarge: return "Value too large";
            case StorageError::kUnsupportedFormat: return "Unsupported SSTable format";
            default: return "Unknown storage error";
        }
    }
};

const std::error_category& storage_error_category() {
    static StorageErrorCategory instance;
    return instance;
}

auto make_error_code(StorageError e) -> std::error_code {
    return {static_cast<int>(e), storage_error_category()};
}

SstableBuilder::SstableBuilder(widedb::io::EventLoop* loop, const std::string& filepath)
    : loop_(loop), filepath_(filepath), filter_(1000, 10) {
    file_ = std::make_unique<widedb::io::AsyncFile>(loop_, filepath_, O_CREAT | O_RDWR | O_TRUNC);
}

void SstableBuilder::flush_data_block() {
    if (current_block_entries_.empty()) return;
    
    // Save first key to index
    index_.push_back({current_block_entries_[0].key, current_offset_});
    
    // Create 4KB block
    auto shared_buf = std::make_shared<widedb::io::IoBuffer>(4096);
    uint8_t* start_ptr = shared_buf->data();
    uint8_t* ptr = start_ptr;
    uint32_t count = current_block_entries_.size();
    std::memcpy(ptr, &count, 4); ptr += 4;
    
    std::vector<uint16_t> restart_points;
    for (const auto& entry : current_block_entries_) {
        restart_points.push_back(static_cast<uint16_t>(ptr - start_ptr));
        uint32_t ksz = entry.key.size();
        std::memcpy(ptr, &ksz, 4); ptr += 4;
        std::memcpy(ptr, entry.key.data(), ksz); ptr += ksz;
        uint32_t vsz = entry.value.size();
        std::memcpy(ptr, &vsz, 4); ptr += 4;
        if (vsz != 0) std::memcpy(ptr, entry.value.data(), vsz);
        ptr += vsz;
        std::memcpy(ptr, &entry.ts, sizeof(Timestamp)); ptr += sizeof(Timestamp);
    }
    
    // Write restart points at the very end of the block
    uint32_t num_restarts = restart_points.size();
    uint16_t restarts_offset = 4096 - 4 - num_restarts * 2;
    std::memset(ptr, 0, (start_ptr + restarts_offset) - ptr);
    std::memcpy(start_ptr + restarts_offset, restart_points.data(), num_restarts * 2);
    std::memcpy(start_ptr + 4096 - 4, &num_restarts, 4);
    
    pending_writes_.push_back(shared_buf);
    current_offset_ += 4096;
    current_block_entries_.clear();
    current_block_size_ = 0;
}

auto SstableBuilder::add(Slice key, Slice value, Timestamp ts) -> std::expected<void, std::error_code> {
    if (finish_called_) return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    // Per-entry size: key + value + timestamp + 2 length prefixes,
    // plus 2 bytes for this entry's restart point.
    // It does NOT include the 8 block-level bytes: 4 for the entry count
    // at the block start and 4 for the restart count at the block end.
    size_t entry_size = 4 + key.size() + 4 + value.size() + sizeof(Timestamp) + 2;

    // Block is full: flush it to make room (+8 is the block overhead above).
    if (current_block_size_ + entry_size + 8 > 4096 && !current_block_entries_.empty()) {
        flush_data_block();
    }

    // Still does not fit even into an empty block -> the value is too large.
    if (current_block_size_ + entry_size + 8 > 4096) {
        return std::unexpected(make_error_code(StorageError::kValueTooLarge));
    }

    filter_.add(key);
    current_block_entries_.push_back({
        std::string(reinterpret_cast<const char*>(key.data()), key.size()),
        std::vector<uint8_t>(value.begin(), value.end()),
        ts
    });
    current_block_size_ += entry_size;
    return {};
}

void SstableBuilder::finish(EmptyCallback cb) {
    if (finish_called_) {
        if (cb) cb(std::unexpected(std::make_error_code(std::errc::operation_not_permitted)));
        return;
    }
    finish_called_ = true;
    flush_data_block();

    // Serialize index block
    uint64_t index_size = 4;
    for (const auto& idx : index_) {
        index_size += 4 + idx.first_key.size() + 8;
    }
    
    auto filter_data = filter_.data();
    uint32_t filter_size = filter_data.size();
    
    // A single io_uring completion must be able to report the footer length.
    const uint64_t payload_bytes = index_size + 4 + filter_size + kFormatTagSize;
    if (payload_bytes + 4 + 4095 > std::numeric_limits<int>::max()) {
        if (cb) cb(std::unexpected(std::make_error_code(std::errc::file_too_large)));
        return;
    }
    uint32_t payload_size = static_cast<uint32_t>(payload_bytes);
    uint32_t total_footer_size = payload_size + 4;
    uint32_t aligned_footer_size = (total_footer_size + 4095) & ~4095;
    
    auto footer_buf = std::make_shared<widedb::io::IoBuffer>(aligned_footer_size);
    uint8_t* ptr = footer_buf->data();
    
    uint32_t padding = (aligned_footer_size - 4) - payload_size;
    std::memset(ptr, 0, padding);
    ptr += padding;
    
    // Write Index
    uint32_t idx_count = index_.size();
    std::memcpy(ptr, &idx_count, 4); ptr += 4;
    for (const auto& idx : index_) {
        uint32_t ksz = idx.first_key.size();
        std::memcpy(ptr, &ksz, 4); ptr += 4;
        std::memcpy(ptr, idx.first_key.data(), ksz); ptr += ksz;
        std::memcpy(ptr, &idx.offset, 8); ptr += 8;
    }
    
    // Write Filter
    std::memcpy(ptr, &filter_size, 4); ptr += 4;
    std::memcpy(ptr, filter_data.data(), filter_size); ptr += filter_size;
    
    std::memcpy(ptr, kFormatMagic, sizeof(kFormatMagic)); ptr += sizeof(kFormatMagic);
    std::memcpy(ptr, &kFormatVersion, sizeof(kFormatVersion));
    std::memcpy(footer_buf->data() + aligned_footer_size - 4, &payload_size, 4);
    
    pending_writes_.push_back(footer_buf);
    
    auto batch = std::make_shared<WriteBatch>();
    batch->file = std::move(file_);
    batch->blocks = std::move(pending_writes_);
    batch->complete = std::move(cb);
    batch->pump();
}

SstableReader::SstableReader(widedb::io::EventLoop* loop, const std::string& filepath)
    : loop_(loop), filepath_(filepath), filter_(10, 10) {}

void SstableReader::init(EmptyCallback cb) {
    if (init_called_) {
        cb(std::unexpected(std::make_error_code(std::errc::operation_not_permitted)));
        return;
    }
    init_called_ = true;
    file_ = std::make_shared<widedb::io::AsyncFile>(loop_, filepath_, O_RDONLY);
    if (!file_->is_open()) {
        cb(std::unexpected(std::error_code(EBADF, std::system_category())));
        return;
    }
    
    // 1. Stat file to get size
    struct stat st;
    if (fstat(file_->fd(), &st) < 0) {
        cb(std::unexpected(std::error_code(errno, std::system_category())));
        return;
    }
    
    if (st.st_size < 4096) {
        cb(std::unexpected(make_error_code(StorageError::kCorruption)));
        return;
    }
    
    // 2. Read the last 4KB block to get the footer
    uint64_t footer_offset = st.st_size - 4096;
    auto shared_buf = std::make_shared<widedb::io::IoBuffer>(4096);
    uint64_t file_size = st.st_size;
    file_->read(footer_offset, shared_buf->span(), [weak = weak_from_this(), cb = std::move(cb), shared_buf, file_size](int res, uint32_t) {
        auto self = weak.lock();
        if (!self) return;
        
        if (res < 0) {
            cb(std::unexpected(std::error_code(-res, std::system_category())));
            return;
        }
        
        if (res != 4096) {
            cb(std::unexpected(make_error_code(StorageError::kCorruption)));
            return;
        }
        uint32_t payload_size;
        std::memcpy(&payload_size, shared_buf->data() + 4096 - 4, 4);
        const uint64_t aligned_size = (static_cast<uint64_t>(payload_size) + 4 + 4095) & ~uint64_t{4095};
        if (payload_size < 8 || aligned_size > file_size || aligned_size > std::numeric_limits<int>::max()) {
            cb(std::unexpected(make_error_code(StorageError::kCorruption)));
            return;
        }

        auto parse_footer = [self, cb](const uint8_t* buf, uint32_t footer_cap, uint32_t payload_sz) {
            const uint8_t* end = buf + footer_cap - 4;
            const uint8_t* ptr = end - payload_sz;
            const auto corrupt = [&] { cb(std::unexpected(make_error_code(StorageError::kCorruption))); };
            uint32_t idx_count;
            std::memcpy(&idx_count, ptr, 4); ptr += 4;
            std::vector<IndexEntry> index;
            for (uint32_t i = 0; i < idx_count; ++i) {
                if (end - ptr < 4) return corrupt();
                uint32_t ksz;
                std::memcpy(&ksz, ptr, 4); ptr += 4;
                if (static_cast<uint64_t>(end - ptr) < static_cast<uint64_t>(ksz) + 8) return corrupt();
                std::string key(reinterpret_cast<const char*>(ptr), ksz); ptr += ksz;
                uint64_t offset;
                std::memcpy(&offset, ptr, 8); ptr += 8;
                index.push_back({std::move(key), offset});
            }
            if (end - ptr < 4) return corrupt();
            uint32_t filter_size;
            std::memcpy(&filter_size, ptr, 4); ptr += 4;
            if (static_cast<size_t>(end - ptr) < filter_size) return corrupt();
            std::span<const uint8_t> filter(ptr, filter_size);
            ptr += filter_size;
            // Legacy tables end immediately after the Bloom filter.
            if (ptr != end) {
                if (end - ptr != kFormatTagSize || std::memcmp(ptr, kFormatMagic, sizeof(kFormatMagic)) != 0)
                    return corrupt();
                uint32_t version;
                std::memcpy(&version, ptr + sizeof(kFormatMagic), sizeof(version));
                if (version != kFormatVersion) {
                    cb(std::unexpected(make_error_code(StorageError::kUnsupportedFormat)));
                    return;
                }
            }
            self->index_ = std::move(index);
            self->filter_ = BloomFilter(filter, 10);
            self->initialized_ = true;
            cb({});
        };

        if (payload_size <= 4092) {
            parse_footer(shared_buf->data(), 4096, payload_size);
        } else {
            const auto aligned_footer_size = static_cast<uint32_t>(aligned_size);
            auto large_buf = std::make_shared<widedb::io::IoBuffer>(aligned_footer_size);
            self->file_->read(file_size - aligned_footer_size, large_buf->span(), 
                [self, cb, large_buf, aligned_footer_size, payload_size, parse_footer](int res, uint32_t) {
                    if (res < 0) {
                        cb(std::unexpected(std::error_code(-res, std::system_category())));
                        return;
                    }
                    if (static_cast<uint32_t>(res) != aligned_footer_size) {
                        cb(std::unexpected(make_error_code(StorageError::kCorruption)));
                        return;
                    }
                    parse_footer(large_buf->data(), aligned_footer_size, payload_size);
                });
        }
    });
}

void SstableReader::get(Slice key, SstableGetCallback cb) {
    if (!filter_.may_contain(key)) {
        cb(std::nullopt);
        return;
    }
    
    std::string k_str(reinterpret_cast<const char*>(key.data()), key.size());
    auto it = std::upper_bound(index_.begin(), index_.end(), k_str, [](const std::string& a, const IndexEntry& b) {
        return a < b.first_key;
    });
    
    if (it == index_.begin()) {
        cb(std::nullopt);
        return;
    }
    
    --it; // The block that might contain the key
    uint64_t block_offset = it->offset;
    
    // Read the block directly using AsyncFile instead of BlockCache
    auto shared_buf = std::make_shared<widedb::io::IoBuffer>(4096);
    file_->read(block_offset, shared_buf->span(), [cb = std::move(cb), k_str, shared_buf](int res, uint32_t) {
        if (res < 0) {
            cb(std::nullopt);
            return;
        }
        
        const uint8_t* ptr = shared_buf->data();
        
        // Binary search using restart points
        uint32_t num_restarts;
        std::memcpy(&num_restarts, ptr + 4096 - 4, 4);
        
        int left = 0;
        int right = num_restarts - 1;

        while (left <= right) {
            int mid = left + (right - left) / 2;
            
            uint16_t offset;
            std::memcpy(&offset, ptr + 4096 - 4 - num_restarts * 2 + mid * 2, 2);
            
            const uint8_t* entry_ptr = ptr + offset;
            uint32_t ksz;
            std::memcpy(&ksz, entry_ptr, 4);
            std::string_view current_key(reinterpret_cast<const char*>(entry_ptr + 4), ksz);
            
            if (current_key == k_str) {
                entry_ptr += 4 + ksz;
                uint32_t vsz;
                std::memcpy(&vsz, entry_ptr, 4); entry_ptr += 4;
                
                std::vector<uint8_t> val_vec(entry_ptr, entry_ptr + vsz);
                cb(val_vec);
                return;
            } else if (current_key < k_str) {
                left = mid + 1;
            } else {
                right = mid - 1;
            }
        }
        
        cb(std::nullopt);
    });
}

} // namespace widedb::storage
