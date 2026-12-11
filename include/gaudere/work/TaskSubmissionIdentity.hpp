#ifndef GAUDERE_WORK_TASK_SUBMISSION_IDENTITY_HPP
#define GAUDERE_WORK_TASK_SUBMISSION_IDENTITY_HPP

#include <gaudere/work/Task.hpp>

namespace gaudere::work {

/** Compare the immutable submission definition, not the mutable lifecycle.
 *
 * A stored task may have already run or completed. A repeated submission is
 * an exact replay only when its ID, idempotency key and all definition fields
 * match. Status, attempts, leases, cancellation and result are deliberately
 * excluded. Never use this comparison as a substitute for an atomic database
 * insert-if-absent or as permission to execute a task again.
 */
[[nodiscard]] inline bool same_task_submission_definition(
    const Task& stored, const Task& submitted) noexcept
{
    return stored.id == submitted.id
        && stored.idempotency_key == submitted.idempotency_key
        && stored.kind == submitted.kind
        && stored.input_content_type == submitted.input_content_type
        && stored.input == submitted.input
        && stored.limits.max_input_bytes == submitted.limits.max_input_bytes
        && stored.limits.max_output_bytes == submitted.limits.max_output_bytes
        && stored.limits.max_runtime == submitted.limits.max_runtime
        && stored.limits.max_attempts == submitted.limits.max_attempts;
}

} // namespace gaudere::work

#endif
