#include "storage/sstable.h"
#include <algorithm>
#include <cstring>
#include <utility>

namespace widedb::storage {

namespace {
constexpr size_t kBlockSize = 4096;

template <class T>
T load(const uint8_t* position) {
    T value;
    std::memcpy(&value, position, sizeof(T));
    return value;
}
} // namespace

auto SstableReader::scan(std::optional<std::string> lower,
                         std::optional<std::string> upper)
    -> std::expected<std::shared_ptr<SstableCursor>, std::error_code> {
    auto self = weak_from_this().lock();
    if (!initialized_ || !self) {
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    }
    return std::shared_ptr<SstableCursor>(
        new SstableCursor(std::move(self), std::move(lower), std::move(upper)));
}

SstableCursor::SstableCursor(std::shared_ptr<SstableReader> reader,
                             std::optional<std::string> lower,
                             std::optional<std::string> upper)
    : reader_(std::move(reader)), lower_(std::move(lower)), upper_(std::move(upper)) {
    const auto& index = reader_->index_;
    if (index.empty() || (lower_ && upper_ && *lower_ >= *upper_)) {
        done_ = true;
        return;
    }
    if (lower_) {
        auto it = std::upper_bound(index.begin(), index.end(), *lower_,
            [](const std::string& key, const auto& item) { return key < item.first_key; });
        if (it != index.begin()) --it;
        block_ = static_cast<size_t>(it - index.begin());
    }
}

void SstableCursor::next(ScanCallback cb) {
    if (!cb) return;
    if (callback_) {
        cb(std::unexpected(std::make_error_code(std::errc::operation_in_progress)));
        return;
    }
    if (error_) {
        cb(std::unexpected(error_));
        return;
    }
    if (done_) {
        cb(std::nullopt);
        return;
    }
    auto self = shared_from_this();
    callback_ = std::move(cb);
    advance();
}

void SstableCursor::cancel() {
    error_ = std::make_error_code(std::errc::operation_canceled);
    // Any pending read still owns the cursor. Complete it only when its CQE arrives.
}

void SstableCursor::complete(ScanResult result) {
    auto cb = std::exchange(callback_, {});
    cb(std::move(result));
}

void SstableCursor::fail(std::error_code error) {
    error_ = error;
    complete(std::unexpected(error_));
}

auto SstableCursor::record_key(size_t i) const -> std::string_view {
    const auto* data = buffer_.data();
    const auto offset = load<uint16_t>(data + kBlockSize - 4 - 2*count_ + 2*i);
    const auto size = load<uint32_t>(data + offset);
    return {reinterpret_cast<const char*>(data + offset + 4), size};
}

void SstableCursor::advance() {
    if (error_) {
        complete(std::unexpected(error_));
        return;
    }

    if (loaded_ && entry_ < count_) {
        const auto key = record_key(entry_);
        if (upper_ && key >= *upper_) {
            done_ = true;
            complete(std::nullopt);
            return;
        }
        const auto* value_size = reinterpret_cast<const uint8_t*>(key.data()) + key.size();
        const auto size = load<uint32_t>(value_size);
        const auto* value = value_size + 4;
        SstableRecord record{std::string(key), {value, value + size},
                             load<Timestamp>(value + size)};
        ++entry_;
        complete(std::move(record));
        return;
    }

    if (loaded_) {
        ++block_;
        loaded_ = false;
    }

    const auto& index = reader_->index_;
    if (block_ == index.size() || (upper_ && index[block_].first_key >= *upper_)) {
        done_ = true;
        complete(std::nullopt);
        return;
    }

    reader_->file_->read(index[block_].offset, buffer_.span(),
        [self = shared_from_this()](int res, uint32_t) {
            if (self->error_) {
                self->complete(std::unexpected(self->error_));
                return;
            }
            if (res < 0) {
                self->fail({-res, std::system_category()});
                return;
            }
            if (static_cast<size_t>(res) != kBlockSize) {
                self->fail(make_error_code(StorageError::kCorruption));
                return;
            }

            self->loaded_ = true;
            self->count_ = load<uint32_t>(self->buffer_.data() + kBlockSize - 4);
            self->entry_ = 0;
            if (self->lower_) {
                size_t left = 0, right = self->count_;
                while (left < right) {
                    const auto mid = left + (right-left)/2;
                    if (self->record_key(mid) < *self->lower_) left = mid + 1;
                    else right = mid;
                }
                self->entry_ = left;
                self->lower_.reset();
            }
            self->advance();
        });
}

} // namespace widedb::storage
