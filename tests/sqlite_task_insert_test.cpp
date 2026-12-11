#include <gaudere/persistence/sqlite/TaskStore.hpp>
#include <gaudere/work/Runtime.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <utility>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using gaudere::persistence::sqlite::TaskStore;
using namespace gaudere::work;
using namespace std::chrono_literals;

int failures = 0;

void expect(const bool condition, const char* message)
{
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << message << '\n';
    }
}

struct TemporaryDatabase {
    TemporaryDatabase()
        : path(std::filesystem::temp_directory_path()
            / ("gaudere-task-insert-" + std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()) + ".db"))
    {
    }

    ~TemporaryDatabase()
    {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        std::filesystem::remove(path.string() + "-wal", ignored);
        std::filesystem::remove(path.string() + "-shm", ignored);
    }

    std::filesystem::path path;
};

Task task(std::string id = "exact-id", std::string key = "exact-key")
{
    Task value;
    value.id = std::move(id);
    value.idempotency_key = std::move(key);
    value.kind = "local.echo";
    value.input_content_type = "application/json";
    value.input = "{\"text\":\"hello\"}";
    value.limits.max_input_bytes = 1024;
    value.limits.max_output_bytes = 2048;
    value.limits.max_runtime = 10s;
    value.limits.max_attempts = 2;
    return value;
}

void test_exact_and_conflicting_replays()
{
    TemporaryDatabase db;
    TaskStore first(db.path.string()), second(db.path.string());
    const auto submitted = task();

    expect(first.insert_if_absent(submitted) == TaskInsertResult::inserted,
           "first insert succeeds");
    expect(second.insert_if_absent(submitted) == TaskInsertResult::duplicate,
           "exact replay through another SQLite connection is duplicate");

    auto altered = submitted;
    altered.id = "different-id";
    expect(second.insert_if_absent(altered) == TaskInsertResult::conflict,
           "different ID with same key conflicts");
    expect(!first.find(altered.id), "key conflict inserts no new row");

    altered = submitted;
    altered.idempotency_key = "different-key";
    expect(second.insert_if_absent(altered) == TaskInsertResult::conflict,
           "same ID with different key conflicts");
    expect(!first.find_by_idempotency_key(altered.idempotency_key),
           "ID conflict does not rewrite the key");

    altered = submitted;
    altered.input = "{\"text\":\"changed\"}";
    expect(second.insert_if_absent(altered) == TaskInsertResult::conflict,
           "modified payload is not an exact replay");

    altered = submitted;
    ++altered.limits.max_attempts;
    expect(second.insert_if_absent(altered) == TaskInsertResult::conflict,
           "modified limits are not an exact replay");

    altered = submitted;
    altered.kind.clear();
    bool invalid = false;
    try {
        (void)second.insert_if_absent(altered);
    } catch (const std::invalid_argument&) {
        invalid = true;
    }
    expect(invalid, "direct store insertion fails closed on invalid Task");

    const auto preserved = first.find(submitted.id);
    expect(preserved && preserved->input == submitted.input
               && preserved->limits.max_attempts == submitted.limits.max_attempts,
           "all conflicts leave persisted definition unchanged");
}

void test_terminal_replay_never_erases_result()
{
    TemporaryDatabase db;
    TaskStore first(db.path.string()), second(db.path.string());
    const auto submitted = task();

    Runtime runtime(first, [] { return TimePoint{} + 5s; });
    runtime.recover();
    expect(runtime.submit(submitted) == SubmitResult::accepted,
           "runtime accepts first submission atomically");
    expect(runtime.start(submitted.id, "worker"), "runtime starts inserted Task");
    expect(runtime.succeed(submitted.id, "{\"ok\":true}", "application/json")
               == FinishResult::accepted, "runtime persists terminal result");

    expect(second.insert_if_absent(submitted) == TaskInsertResult::duplicate,
           "exact terminal replay never writes a new Task");
    bool refused_pending_reset = false;
    try {
        first.save(submitted); // old raw UPSERT path must not reset succeeded.
    } catch (const std::runtime_error&) {
        refused_pending_reset = true;
    }
    expect(refused_pending_reset,
           "raw save cannot reset a terminal Task back to pending");
    expect(runtime.submit(submitted) == SubmitResult::duplicate,
           "runtime classifies exact terminal replay as duplicate");

    auto altered = submitted;
    altered.input = "{\"text\":\"malicious\"}";
    expect(runtime.submit(altered) == SubmitResult::invalid,
           "runtime reports modified replay as conflict");

    const auto persisted = second.find(submitted.id);
    expect(persisted && persisted->status == TaskStatus::succeeded
               && persisted->result
               && persisted->result->output == "{\"ok\":true}"
               && persisted->attempts_started == 1,
           "terminal status, attempts and result survive all replays");
}

void test_save_does_not_redefine_existing_task()
{
    TemporaryDatabase db;
    TaskStore store(db.path.string());
    const auto submitted = task();
    expect(store.insert_if_absent(submitted) == TaskInsertResult::inserted,
           "base definition inserted for lifecycle guard test");
    auto modified = submitted;
    modified.input = "{\"text\":\"redefined\"}";
    bool refused_input = false;
    try {
        store.save(modified);
    } catch (const std::runtime_error&) {
        refused_input = true;
    }
    expect(refused_input, "raw lifecycle save cannot rewrite immutable payload");

    modified = submitted;
    modified.idempotency_key = "replaced-key";
    bool refused_key = false;
    try {
        store.save(modified);
    } catch (const std::runtime_error&) {
        refused_key = true;
    }
    expect(refused_key, "raw lifecycle save cannot rewrite idempotency key");
    const auto unchanged = store.find(submitted.id);
    expect(unchanged && unchanged->input == submitted.input
               && unchanged->idempotency_key == submitted.idempotency_key
               && unchanged->status == TaskStatus::pending,
           "refused legacy writes leave row intact");
}

void test_simultaneous_submissions()
{
    TemporaryDatabase db;
    constexpr int worker_count = 8;
    std::vector<std::unique_ptr<TaskStore>> stores;
    stores.reserve(worker_count);
    for (int i = 0; i < worker_count; ++i) {
        stores.emplace_back(std::make_unique<TaskStore>(db.path.string()));
    }

    std::atomic<int> ready{0}, inserted{0}, duplicates{0}, conflicts{0}, exceptions{0};
    std::atomic<bool> release{false};
    std::vector<std::thread> threads;
    threads.reserve(worker_count);
    for (int i = 0; i < worker_count; ++i) {
        threads.emplace_back([&, i] {
            ++ready;
            while (!release.load()) {
                std::this_thread::yield();
            }
            // Half the contenders deliberately use a different immutable input.
            auto contender = task();
            if (i % 2) {
                contender.input = "{\"text\":\"other\"}";
            }
            try {
                switch (stores[i]->insert_if_absent(contender)) {
                case TaskInsertResult::inserted: ++inserted; break;
                case TaskInsertResult::duplicate: ++duplicates; break;
                case TaskInsertResult::conflict: ++conflicts; break;
                }
            } catch (const std::exception& error) {
                std::cerr << "FAIL: contender exception " << error.what() << '\n';
                ++exceptions;
            }
        });
    }
    while (ready.load() < worker_count) {
        std::this_thread::yield();
    }
    release = true;
    for (auto& thread : threads) {
        thread.join();
    }
    expect(exceptions == 0, "no concurrent SQLite exception");
    expect(inserted == 1, "concurrent connections admit exactly one Task");
    expect(duplicates == worker_count / 2 - 1,
           "same definition contenders are duplicates");
    expect(conflicts == worker_count / 2,
           "different definition contenders are conflicts");
    expect(stores[0]->find("exact-id").has_value(),
           "winner remains stored after contention");
}

} // namespace

int main()
{
    test_exact_and_conflicting_replays();
    test_terminal_replay_never_erases_result();
    test_save_does_not_redefine_existing_task();
    test_simultaneous_submissions();
    if (failures != 0) {
        std::cerr << failures << " test(s) failed\n";
        return 1;
    }
    std::cout << "Task atomic insertion tests passed\n";
    return 0;
}
