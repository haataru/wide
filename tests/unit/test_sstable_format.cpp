#include "storage/sstable.h"
#include <gtest/gtest.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>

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

using Bytes = std::vector<uint8_t>;

// Hand-encoded independently of the writer, including the XXH32 probes for "a".
Bytes fixture(bool tagged) {
    Bytes file(8192, 0);
    const Bytes record{1,0,0,0, 1,0,0,0,'a', 1,0,0,0,'v', 8,7,6,5,4,3,2,1};
    std::copy(record.begin(), record.end(), file.begin());
    file[4090] = 4;
    file[4092] = 1;
    Bytes payload{1,0,0,0, 1,0,0,0,'a', 0,0,0,0,0,0,0,0, 0xe2,0x04,0,0};
    const auto filter = payload.size();
    payload.resize(filter + 1250);
    for (unsigned bit : {6315, 2365, 1119, 9873, 8627, 7381}) {
        payload[filter + bit/8] |= 1U << (bit%8);
    }
    if (tagged) payload.insert(payload.end(), {'W','I','D','E',1,0,0,0});
    std::copy(payload.begin(), payload.end(), file.end() - 4 - payload.size());
    file[8188] = payload.size() & 0xff;
    file[8189] = payload.size() >> 8;
    return file;
}

void expect_get(EventLoop& loop, SstableReader& reader, std::string_view key, std::string_view value) {
    bool done = false;
    reader.get(bytes(key), [&](auto result) {
        done = true;
        EXPECT_TRUE(result);
        if (result) { EXPECT_EQ(std::string(result->begin(), result->end()), value); }
    });
    EXPECT_TRUE(wait_for(loop, done));
}
} // namespace

TEST(SstableFormatTest, WritesExactV1Bytes) {
    const std::string path = "test_sstable_v1_golden.sst";
    EventLoop loop;
    bool done = false;
    {
        SstableBuilder builder(&loop, path);
        ASSERT_TRUE(builder.add(bytes("a"), bytes("v"), 0x0102030405060708ULL));
        builder.finish([&](auto r) { EXPECT_TRUE(r); done = true; });
        EXPECT_FALSE(builder.add(bytes("b"), bytes("v"), 0));
        bool duplicate = false;
        builder.finish([&](auto r) { EXPECT_FALSE(r); duplicate = true; });
        EXPECT_TRUE(duplicate);
    } // caller doesn't own the builder while the writes are in flight
    ASSERT_TRUE(wait_for(loop, done));
    std::ifstream in(path, std::ios::binary);
    ASSERT_TRUE(in);
    Bytes actual{std::istreambuf_iterator<char>(in), {}};
    EXPECT_EQ(actual, fixture(true));
    std::filesystem::remove(path);
}

TEST(SstableFormatTest, ReadsLegacyAndV1AndRejectsFutureVersion) {
    const std::string path = "test_sstable_read_versions.sst";
    EventLoop loop;
    for (int version : {0, 1, 2}) {
        auto file = fixture(version != 0);
        if (version == 2) file[file.size() - 8] = 2;
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(file.data()), file.size());
        auto reader = std::make_shared<SstableReader>(&loop, path);
        bool done = false;
        reader->init([&](auto r) {
            done = true;
            if (version != 2) { EXPECT_TRUE(r); }
            else {
                EXPECT_FALSE(r);
                if (!r) { EXPECT_EQ(r.error(), make_error_code(StorageError::kUnsupportedFormat)); }
            }
        });
        ASSERT_TRUE(wait_for(loop, done));
        if (version != 2) expect_get(loop, *reader, "a", "v");
    }
    std::filesystem::remove(path);
}

TEST(SstableFormatTest, ReopensMultiPageFooterAndReadsAcrossWriteBatches) {
    const std::string path = "test_sstable_multi_footer.sst";
    EventLoop loop;
    SstableBuilder builder(&loop, path);
    const std::string value(3900, 'V');
    auto key = [](int i) { return std::to_string(1000+i) + std::string(80, 'K'); };
    for (int i = 0; i < 80; ++i) ASSERT_TRUE(builder.add(bytes(key(i)), bytes(value), i));
    bool done = false;
    builder.finish([&](auto r) { EXPECT_TRUE(r); done = true; });
    ASSERT_TRUE(wait_for(loop, done));
    ASSERT_GT(std::filesystem::file_size(path), 81u * 4096u);
    auto reader = std::make_shared<SstableReader>(&loop, path);
    done = false;
    reader->init([&](auto r) { EXPECT_TRUE(r); done = true; });
    ASSERT_TRUE(wait_for(loop, done));
    for (int i : {0, 63, 64, 79}) expect_get(loop, *reader, key(i), value);
    std::filesystem::remove(path);
}

TEST(SstableFinishTest, ReportsFirstWriteErrorOnce) {
    EventLoop loop;
    SstableBuilder builder(&loop, "/dev/full");
    std::string value(3500, 'x');
    for (int i = 0; i < 70; ++i) ASSERT_TRUE(builder.add(bytes(std::to_string(100+i)), bytes(value), i));
    int calls = 0;
    bool done = false;
    builder.finish([&](auto r) {
        ++calls;
        done = true;
        EXPECT_FALSE(r);
        if (!r) { EXPECT_EQ(r.error().value(), ENOSPC); }
    });
    ASSERT_TRUE(wait_for(loop, done));
    loop.run_once();
    EXPECT_EQ(calls, 1);
}

TEST(SstableFinishTest, SuccessfulWriteDoesNotHideFsyncError) {
    // Linux /dev/null accepts every byte but rejects fsync with EINVAL.
    EventLoop loop;
    SstableBuilder builder(&loop, "/dev/null");
    bool done = false;
    builder.finish([&](auto r) {
        done = true;
        EXPECT_FALSE(r);
        if (!r) { EXPECT_EQ(r.error().value(), EINVAL); }
    });
    ASSERT_TRUE(wait_for(loop, done));
}
