#include <storage/sstable.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>

using namespace widedb::storage;
using widedb::io::EventLoop;

namespace {
auto bytes(std::string_view text) -> Slice {
    return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}
struct TempDirectory {
    std::string path;
    ~TempDirectory() { if (!path.empty()) std::filesystem::remove_all(path); }
};
} // namespace

int main() {
    std::string pattern = (std::filesystem::temp_directory_path()/"wide-example-XXXXXX").string();
    auto directory = mkdtemp(pattern.data());
    if (!directory) return 1;
    TempDirectory temp{directory};
    const auto path = temp.path + "/example.sst";

    EventLoop loop;
    bool done = false;
    bool ok = false;
    {
        SstableBuilder builder(&loop, path);
        if (!builder.add(bytes("a"), bytes("alpha"), 1) ||
            !builder.add(bytes("b"), bytes("beta"), 2)) return 1;
        builder.finish([&](auto result) { ok = bool(result); done = true; });
        while (!done) loop.run_once();
        if (!ok) return 1;
    }

    auto reader = std::make_shared<SstableReader>(&loop, path);
    done = false;
    reader->init([&](auto result) { ok = bool(result); done = true; });
    while (!done) loop.run_once();
    if (!ok) return 1;

    done = false;
    reader->get(bytes("b"), [&](auto value) {
        ok = value && std::string(value->begin(), value->end()) == "beta";
        done = true;
    });
    while (!done) loop.run_once();
    if (!ok) return 1;

    auto cursor = reader->scan();
    if (!cursor) return 1;
    for (const auto& wanted : {std::string("a"), std::string("b")}) {
        std::optional<ScanResult> next;
        (*cursor)->next([&](auto r) { next = std::move(r); });
        while (!next) loop.run_once();
        if (!*next || !**next || (***next).key != wanted) return 1;
        std::cout << (***next).key << ": "
                  << std::string((***next).value.begin(), (***next).value.end()) << '\n';
    }
    std::optional<ScanResult> last;
    (*cursor)->next([&](auto r) { last = std::move(r); });
    while (!last) loop.run_once();
    return (*last && !**last) ? 0 : 1;
}
