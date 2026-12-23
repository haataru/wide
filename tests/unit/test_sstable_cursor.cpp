#include "storage/sstable.h"
#include <gtest/gtest.h>
#include <chrono>
#include <filesystem>

using namespace widedb::storage;
using widedb::io::EventLoop;

namespace {
Slice bytes(std::string_view s) {
    return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

bool wait_for(EventLoop& loop, const bool& done) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done && std::chrono::steady_clock::now() < deadline) loop.run_once();
    return done;
}

std::string key_of(int n) { return std::to_string(10000 + 2*n); }

class CursorTest : public testing::Test {
protected:
    EventLoop loop;
    const std::string path = "test_cursor.sst";
    std::shared_ptr<SstableReader> reader;

    void TearDown() override {
        reader.reset();
        std::filesystem::remove(path);
    }

    void open_table(int n, int value_size = 100) {
        SstableBuilder builder(&loop, path);
        for (int i = 0; i < n; ++i) {
            ASSERT_TRUE(builder.add(bytes(key_of(i)), bytes(std::string(value_size, 'a'+i%26)), i));
        }
        bool done = false;
        builder.finish([&](auto r) { EXPECT_TRUE(r); done = true; });
        ASSERT_TRUE(wait_for(loop, done));
        reader = std::make_shared<SstableReader>(&loop, path);
        done = false;
        reader->init([&](auto r) { EXPECT_TRUE(r); done = true; });
        ASSERT_TRUE(wait_for(loop, done));
    }

    ScanResult next(SstableCursor& cursor, int* completions = nullptr) {
        ScanResult result = std::nullopt;
        bool done = false;
        cursor.next([&](ScanResult r) { result = std::move(r); done = true; });
        while (!done) {
            if (completions) *completions += loop.run_once();
            else loop.run_once();
        }
        return result;
    }

    void expect_range(SstableCursor& cursor, int start, int end, int value_size = 100,
                      int* completions = nullptr) {
        for (int i = start; i < end; ++i) {
            auto result = next(cursor, completions);
            ASSERT_TRUE(result && *result);
            EXPECT_EQ((**result).key, key_of(i));
            EXPECT_EQ((**result).timestamp, static_cast<Timestamp>(i));
            EXPECT_EQ((**result).value, std::vector<uint8_t>(value_size, 'a'+i%26));
        }
        auto end_result = next(cursor, completions);
        ASSERT_TRUE(end_result);
        EXPECT_FALSE(*end_result);
        auto repeated_end = next(cursor, completions);
        ASSERT_TRUE(repeated_end);
        EXPECT_FALSE(*repeated_end);
    }
};
} // namespace

TEST_F(CursorTest, ScansAllRecordsAndReadsOneBlockOnce) {
    ASSERT_NO_FATAL_FAILURE(open_table(800));
    auto cursor = reader->scan();
    ASSERT_TRUE(cursor);
    int reads = 0;
    expect_range(**cursor, 0, 800, 100, &reads);
    // 123 bytes per record including restart; 33 records per 4 KiB block.
    EXPECT_EQ(reads, 25);
}

TEST_F(CursorTest, RangesSeekWithInclusiveLowerAndExclusiveUpper) {
    ASSERT_NO_FATAL_FAILURE(open_table(500));
    auto cursor = reader->scan(key_of(401), key_of(406));
    ASSERT_TRUE(cursor);
    int reads = 0;
    expect_range(**cursor, 401, 406, 100, &reads);
    EXPECT_EQ(reads, 1);

    cursor = reader->scan("10067", "10139");
    ASSERT_TRUE(cursor);
    expect_range(**cursor, 34, 70);
    cursor = reader->scan(std::nullopt, key_of(1));
    ASSERT_TRUE(cursor);
    expect_range(**cursor, 0, 1);
    cursor = reader->scan(key_of(499));
    ASSERT_TRUE(cursor);
    expect_range(**cursor, 499, 500);
    cursor = reader->scan(key_of(500));
    ASSERT_TRUE(cursor);
    expect_range(**cursor, 500, 500);

    for (const auto& bounds : {std::pair{"10000", "10000"}, {"10002", "10000"}, {"0", "1"}}) {
        cursor = reader->scan(bounds.first, bounds.second);
        ASSERT_TRUE(cursor);
        reads = 0;
        expect_range(**cursor, 0, 0, 100, &reads);
        EXPECT_EQ(reads, 0);
    }
}

TEST_F(CursorTest, EmptyTableAndUninitializedReader) {
    auto unopened = std::make_shared<SstableReader>(&loop, path);
    EXPECT_FALSE(unopened->scan());
    ASSERT_NO_FATAL_FAILURE(open_table(0));
    auto cursor = reader->scan();
    ASSERT_TRUE(cursor);
    int reads = 0;
    expect_range(**cursor, 0, 0, 100, &reads);
    EXPECT_EQ(reads, 0);
}

TEST_F(CursorTest, LargeValuesAndIndependentReaders) {
    ASSERT_NO_FATAL_FAILURE(open_table(80, 4000));
    auto first = reader->scan(key_of(63), key_of(66));
    auto second = reader->scan(key_of(40), key_of(42));
    ASSERT_TRUE(first && second);
    bool point_done = false;
    reader->get(bytes(key_of(64)), [&](auto v) {
        EXPECT_TRUE(v);
        point_done = true;
    });
    reader.reset();
    EXPECT_EQ((**next(**first)).key, key_of(63));
    EXPECT_EQ((**next(**second)).key, key_of(40));
    EXPECT_EQ((**next(**first)).key, key_of(64));
    EXPECT_EQ((**next(**second)).key, key_of(41));
    expect_range(**first, 65, 66, 4000);
    expect_range(**second, 42, 42, 4000);
    EXPECT_TRUE(wait_for(loop, point_done));
}

TEST_F(CursorTest, BusyCancellationAndPendingLifetime) {
    ASSERT_NO_FATAL_FAILURE(open_table(500));
    auto cursor = reader->scan();
    ASSERT_TRUE(cursor);
    bool completed = false;
    (*cursor)->next([&](auto result) {
        EXPECT_FALSE(result);
        if (!result) { EXPECT_EQ(result.error(), std::errc::operation_canceled); }
        completed = true;
    });
    bool busy = false;
    (*cursor)->next([&](auto result) {
        EXPECT_FALSE(result);
        if (!result) { EXPECT_EQ(result.error(), std::errc::operation_in_progress); }
        busy = true;
    });
    EXPECT_TRUE(busy);
    (*cursor)->cancel();
    ASSERT_TRUE(wait_for(loop, completed));
    auto cancelled = next(**cursor);
    ASSERT_FALSE(cancelled);
    EXPECT_EQ(cancelled.error(), std::errc::operation_canceled);

    cursor = reader->scan();
    ASSERT_TRUE(cursor);
    completed = false;
    (*cursor)->next([&](auto result) {
        EXPECT_TRUE(result && *result);
        completed = true;
    });
    cursor->reset();
    reader.reset();
    EXPECT_TRUE(wait_for(loop, completed));
}

TEST_F(CursorTest, LocalReadFailureIsStickyNotEof) {
    ASSERT_NO_FATAL_FAILURE(open_table(5));
    // Simulate local storage becoming unavailable after the index was loaded.
    std::filesystem::resize_file(path, 0);
    auto cursor = reader->scan();
    ASSERT_TRUE(cursor);
    auto first = next(**cursor);
    ASSERT_FALSE(first);
    EXPECT_EQ(first.error(), make_error_code(StorageError::kCorruption));
    auto second = next(**cursor);
    ASSERT_FALSE(second);
    EXPECT_EQ(second.error(), first.error());
}

TEST_F(CursorTest, BinaryKeysAndOwnedRecordSurvivesBlockTransition) {
    const std::string value(4000, 'V');
    SstableBuilder builder(&loop, path);
    std::string a("a\0", 2), b("a\x80", 2), c("a\xff", 2);
    for (const auto& key : {a, b, c}) ASSERT_TRUE(builder.add(bytes(key), bytes(value), 42));
    bool done = false;
    builder.finish([&](auto result) { EXPECT_TRUE(result); done = true; });
    ASSERT_TRUE(wait_for(loop, done));
    reader = std::make_shared<SstableReader>(&loop, path);
    done = false;
    reader->init([&](auto r) { EXPECT_TRUE(r); done = true; });
    ASSERT_TRUE(wait_for(loop, done));
    auto cursor = reader->scan(a, c);
    ASSERT_TRUE(cursor);
    auto first = next(**cursor);
    ASSERT_TRUE(first && *first);
    auto second = next(**cursor);
    ASSERT_TRUE(second && *second);
    EXPECT_EQ((**first).key, a);
    EXPECT_EQ((**second).key, b);
    auto end = next(**cursor);
    ASSERT_TRUE(end);
    EXPECT_FALSE(*end);
}
