#include <gaudere/work/TaskSubmissionIdentity.hpp>

#include <chrono>
#include <iostream>
#include <string>

namespace {

using gaudere::work::Task;
using gaudere::work::TaskResult;
using gaudere::work::TaskStatus;
using gaudere::work::same_task_submission_definition;

int failures = 0;

void expect(const bool condition, const char* message)
{
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << message << '\n';
    }
}

Task original()
{
    Task task;
    task.id = "task-1";
    task.idempotency_key = "cycle-v2:fixed-key";
    task.kind = "local.cycle";
    task.input_content_type = "application/json";
    task.input = "{\"revision\":17}";
    task.limits.max_input_bytes = 1024;
    task.limits.max_output_bytes = 4096;
    task.limits.max_runtime = std::chrono::milliseconds{1500};
    task.limits.max_attempts = 2;
    return task;
}

void test_exact_and_lifecycle_independence()
{
    const auto submitted = original();
    auto stored = submitted;

    expect(same_task_submission_definition(stored, submitted),
           "exact task definition is a replay");

    stored.status = TaskStatus::succeeded;
    stored.attempts_started = 1;
    stored.result = TaskResult{"application/json", "{\"ok\":true}", {}, {}};
    expect(same_task_submission_definition(stored, submitted),
           "completed task still retains its original submission definition");

    stored.cancel_reason = "historical field";
    expect(same_task_submission_definition(stored, submitted),
           "mutable cancellation information is excluded");
}

void test_conflicts()
{
    const auto submitted = original();
    auto altered = submitted;

    altered.id = "other-id";
    expect(!same_task_submission_definition(altered, submitted),
           "different ID conflicts");

    altered = submitted;
    altered.idempotency_key = "different-key";
    expect(!same_task_submission_definition(altered, submitted),
           "different idempotency key conflicts");

    altered = submitted;
    altered.kind = "different-kind";
    expect(!same_task_submission_definition(altered, submitted),
           "different kind conflicts");

    altered = submitted;
    altered.input_content_type = "text/plain";
    expect(!same_task_submission_definition(altered, submitted),
           "different input content type conflicts");

    altered = submitted;
    altered.input = "{\"revision\":18}";
    expect(!same_task_submission_definition(altered, submitted),
           "different input payload conflicts");

    altered = submitted;
    ++altered.limits.max_input_bytes;
    expect(!same_task_submission_definition(altered, submitted),
           "different input limit conflicts");

    altered = submitted;
    ++altered.limits.max_output_bytes;
    expect(!same_task_submission_definition(altered, submitted),
           "different output limit conflicts");

    altered = submitted;
    altered.limits.max_runtime += std::chrono::milliseconds{1};
    expect(!same_task_submission_definition(altered, submitted),
           "different runtime limit conflicts");

    altered = submitted;
    ++altered.limits.max_attempts;
    expect(!same_task_submission_definition(altered, submitted),
           "different attempt limit conflicts");
}

} // namespace

int main()
{
    test_exact_and_lifecycle_independence();
    test_conflicts();
    if (failures != 0) {
        std::cerr << failures << " test(s) failed\n";
        return 1;
    }
    std::cout << "Task submission identity tests passed\n";
    return 0;
}
