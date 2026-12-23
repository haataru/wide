#include "storage/sstable.h"

#include <gtest/gtest.h>
#include <array>
#include <chrono>
#include <filesystem>
#include <numeric>

using namespace widedb::storage;
using widedb::io::EventLoop;

namespace {
constexpr int kRows = 12000;

std::string key_of(int i) {
    return "key:" + std::to_string(100000+i);
}

std::vector<uint8_t> value_of(int i) {
    constexpr std::array<size_t, 9> sizes{0, 1, 15, 127, 511, 1024, 2048, 3999, 4060};
    std::vector<uint8_t> value(sizes[i % sizes.size()]);
    for (size_t j = 0; j < value.size(); ++j) {
        value[j] = static_cast<uint8_t>((i * 13 + j * 7) % 256);
    }
    return value;
}

Slice bytes(std::string_view s) {
    return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

void drain(EventLoop& loop, const bool& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (!done && std::chrono::steady_clock::now() < deadline) loop.run_once();
    ASSERT_TRUE(done);
}

class DatasetTest : public testing::Test {
protected:
    const std::string path = "test_large_dataset.sst";
    EventLoop loop;

    void TearDown() override { std::filesystem::remove(path); }

    void write_table() {
        SstableBuilder builder(&loop, path);
        for (int i = 0; i < kRows; ++i) {
            ASSERT_TRUE(builder.add(bytes(key_of(i)), value_of(i), 1000+i));
        }
        bool done = false;
        builder.finish([&](auto r) { EXPECT_TRUE(r); done = true; });
        ASSERT_NO_FATAL_FAILURE(drain(loop, done));
        ASSERT_EQ(std::filesystem::file_size(path) % 4096u, 0u);
        ASSERT_GT(std::filesystem::file_size(path), 8u*1024u*1024u);
    }

    auto open_table() -> std::shared_ptr<SstableReader> {
        auto reader = std::make_shared<SstableReader>(&loop, path);
        bool done = false;
        reader->init([&](auto r) { EXPECT_TRUE(r); done = true; });
        drain(loop, done);
        return reader;
    }
};
} // namespace

TEST_F(DatasetTest, ConcurrentLookupBatchesAcrossReopens) {
    ASSERT_NO_FATAL_FAILURE(write_table());
    for (int reopen = 0; reopen < 2; ++reopen) {
        auto reader = open_table();
        for (int start = 0; start < 1024; start += 32) {
            int remaining = 32;
            bool done = false;
            for (int i = start; i < start+32; ++i) {
                // Relatively prime stride yields distinct probes across the table.
                const int row = (i*7919 + reopen*4729) % kRows;
                reader->get(bytes(key_of(row)), [&, row](auto result) {
                    EXPECT_TRUE(result);
                    if (result) { EXPECT_EQ(*result, value_of(row)); }
                    done = --remaining == 0;
                });
            }
            ASSERT_NO_FATAL_FAILURE(drain(loop, done));
        }
        bool done = false;
        reader->get(bytes("key:999999"), [&](auto value) { EXPECT_FALSE(value); done = true; });
        ASSERT_NO_FATAL_FAILURE(drain(loop, done));
    }
}

TEST_F(DatasetTest, IndependentConcurrentCursorsCoverEveryRow) {
    ASSERT_NO_FATAL_FAILURE(write_table());
    auto reader = open_table();

    constexpr size_t kCursors = 4;
    using Cursor = std::shared_ptr<SstableCursor>;
    std::array<Cursor, kCursors> cursors;
    std::array<int, kCursors> positions;
    std::array<int, kCursors> limits;
    for (size_t i = 0; i < kCursors; ++i) {
        positions[i] = i * (kRows/kCursors);
        limits[i] = (i+1) * (kRows/kCursors);
        auto result = reader->scan(key_of(positions[i]), key_of(limits[i]));
        ASSERT_TRUE(result);
        cursors[i] = std::move(*result);
    }
    reader.reset(); // cursors own the descriptor and shared index

    std::array<bool, kCursors> eof{};
    std::array<bool, kCursors> busy{};
    size_t visited = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::accumulate(eof.begin(), eof.end(), size_t{0}) != kCursors) {
        for (size_t i = 0; i < kCursors; ++i) {
            if (eof[i] || busy[i]) continue;
            busy[i] = true;
            cursors[i]->next([&, i](auto result) {
                busy[i] = false;
                EXPECT_TRUE(result);
                if (!result || !*result) {
                    EXPECT_EQ(positions[i], limits[i]);
                    eof[i] = true;
                    return;
                }
                const auto& record = **result;
                EXPECT_EQ(record.key, key_of(positions[i]));
                EXPECT_EQ(record.value, value_of(positions[i]));
                EXPECT_EQ(record.timestamp, static_cast<Timestamp>(1000 + positions[i]));
                ++positions[i];
                ++visited;
            });
        }
        loop.run_once();
        ASSERT_LT(std::chrono::steady_clock::now(), deadline);
    }
    EXPECT_EQ(visited, kRows);
}
