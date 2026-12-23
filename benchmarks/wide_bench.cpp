#include "storage/sstable.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <sys/resource.h>
#include <unistd.h>

namespace {
using namespace widedb::storage;
using widedb::io::EventLoop;
using Clock = std::chrono::steady_clock;

struct TempTable {
    std::string directory;
    ~TempTable() { if (!directory.empty()) std::filesystem::remove_all(directory); }
};

struct Measure {
    std::vector<double> latency_us;
    double seconds = 0;
    uint64_t completions = 0;
    uint64_t rows = 0;
    uint64_t bytes = 0;
};

auto as_slice(std::string_view s) -> Slice {
    return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

auto key_at(uint64_t row) -> std::string {
    return std::to_string(1000000000ULL + row);
}

bool parse(std::string_view text, uint64_t& value) {
    auto [end, error] = std::from_chars(text.data(), text.data()+text.size(), value);
    return error == std::errc{} && end == text.data()+text.size();
}

void wait(EventLoop& loop, bool& done, Measure& m) {
    while (!done) m.completions += loop.run_once();
}

auto elapsed_us(Clock::time_point start) -> double {
    return std::chrono::duration<double, std::micro>(Clock::now()-start).count();
}

void report(std::string_view phase, Measure m, uint64_t file_bytes) {
    std::sort(m.latency_us.begin(), m.latency_us.end());
    const auto p = [&](size_t pct) {
        if (m.latency_us.empty()) return 0.0;
        return m.latency_us[(pct*m.latency_us.size() + 99)/100 - 1];
    };
    struct rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    std::cout << phase
              << ",seconds=" << m.seconds
              << ",rows=" << m.rows
              << ",logical_bytes=" << m.bytes
              << ",rows_per_second=" << m.rows/m.seconds
              << ",logical_MiB_per_second=" << m.bytes/(1024.0*1024.0*m.seconds)
              << ",io_completions=" << m.completions
              << ",io_completions_per_second=" << m.completions/m.seconds
              << ",latency_samples=" << m.latency_us.size()
              << ",p50_us=" << p(50)
              << ",p99_us=" << p(99)
              << ",file_bytes=" << file_bytes
              << ",process_peak_RSS_KiB=" << usage.ru_maxrss << '\n';
}
} // namespace

int main(int argc, char** argv) {
    uint64_t rows = 100000, value_bytes = 128, lookups = 10000;
    if (argc != 1 && (argc != 4 || !parse(argv[1], rows) ||
                      !parse(argv[2], value_bytes) || !parse(argv[3], lookups))) {
        std::cerr << "usage: wide_bench [rows value_bytes point_reads]\n";
        return 2;
    }
    if (!rows || rows > 100000000 || value_bytes > 4060 || !lookups || lookups > 100000000) {
        std::cerr << "rows and point_reads must be 1..100000000; value_bytes 0..4060\n";
        return 2;
    }
    TempTable temp;
    std::string pattern = (std::filesystem::temp_directory_path()/"wide-bench-XXXXXX").string();
    auto directory = mkdtemp(pattern.data());
    if (!directory) { std::perror("mkdtemp"); return 1; }
    temp.directory = directory;
    const auto path = temp.directory + "/table.sst";

    EventLoop loop;
    const std::string value(value_bytes, 'x');
    const std::vector<uint8_t> expected(value.begin(), value.end());
    std::cout << "rows=" << rows << ",value_bytes=" << value_bytes
              << ",point_reads=" << lookups << ",dataset=" << path << '\n';

    Measure write;
    auto start = Clock::now();
    bool success = true;
    bool done = false;
    {
        SstableBuilder builder(&loop, path);
        for (uint64_t i = 0; i < rows; ++i) {
            if (!builder.add(as_slice(key_at(i)), as_slice(value), i)) {
                std::cerr << "add failed at row " << i << '\n'; return 1;
            }
        }
        // Exactly one durable transaction, so write latency represents finish(),
        // not an artificial per-entry persistence guarantee.
        auto finishing = Clock::now();
        builder.finish([&](auto r) { success = bool(r); done = true; });
        wait(loop, done, write);
        write.latency_us.push_back(elapsed_us(finishing));
    }
    if (!success) { std::cerr << "durable finish failed\n"; return 1; }
    write.seconds = elapsed_us(start)/1000000.0;
    write.rows = rows;
    write.bytes = rows*(10+value_bytes);
    auto file_bytes = std::filesystem::file_size(path);
    report("durable_write_finish_latency", std::move(write), file_bytes);

    auto reader = std::make_shared<SstableReader>(&loop, path);
    Measure init;
    done = false;
    reader->init([&](auto r) { success = bool(r); done = true; });
    wait(loop, done, init);
    if (!success) { std::cerr << "init failed\n"; return 1; }

    Measure scan;
    scan.latency_us.reserve(rows);
    start = Clock::now();
    auto cursor = reader->scan();
    if (!cursor) return 1;
    for (uint64_t i = 0; i <= rows; ++i) {
        std::optional<ScanResult> result;
        done = false;
        auto at = Clock::now();
        (*cursor)->next([&](auto r) { result = std::move(r); done = true; });
        wait(loop, done, scan);
        if (!result || !*result) { std::cerr << "scan failed\n"; return 1; }
        if (i == rows) {
            if (**result) { std::cerr << "expected EOF\n"; return 1; }
            break;
        }
        scan.latency_us.push_back(elapsed_us(at));
        if (!(**result) || (***result).key != key_at(i) ||
            (***result).timestamp != i || (***result).value != expected) {
            std::cerr << "wrong scan row\n"; return 1;
        }
    }
    scan.seconds = elapsed_us(start)/1000000.0;
    scan.rows = rows;
    scan.bytes = rows*(10+value_bytes);
    report("warm_scan_next_latency", std::move(scan), file_bytes);

    Measure point;
    point.latency_us.reserve(lookups);
    start = Clock::now();
    uint64_t state = 0x9e3779b97f4a7c15ULL;
    for (uint64_t i = 0; i < lookups; ++i) {
        // Fixed-seed, deterministic LCG; deliberately single-request latency.
        state = state*6364136223846793005ULL + 1;
        auto at = Clock::now();
        done = false;
        std::optional<std::vector<uint8_t>> result;
        reader->get(as_slice(key_at((state >> 16) % rows)),
                    [&](auto r) { result = std::move(r); done = true; });
        wait(loop, done, point);
        point.latency_us.push_back(elapsed_us(at));
        if (!result || *result != expected) {
            std::cerr << "wrong lookup result\n"; return 1;
        }
    }
    point.seconds = elapsed_us(start)/1000000.0;
    point.rows = lookups;
    point.bytes = lookups*(10+value_bytes);
    report("warm_point_get_latency", std::move(point), file_bytes);
}
