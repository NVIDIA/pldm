// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright OpenBMC Authors
#pragma once

#include <sdbusplus/async.hpp>

#include <memory>
#include <utility>

namespace pldm
{
namespace utils
{

/** @brief Await @p task while holding @p owner.
 *
 *  For detached operations on an object that a teardown can drop while the
 *  operation is suspended: the by-value @p owner lives in this coroutine's
 *  frame until @p task completes, so the object @p task runs on stays alive.
 *  exec::task is lazy (initial_suspend is suspend_always), so @p task does not
 *  run before it is awaited here. Arguments of @p task are bound when it is
 *  created; pass them by value.
 *
 *  @param[in] owner - shared owner of the object @p task runs on
 *  @param[in] task - the operation
 *  @return the result of @p task
 */
template <class Owner, class R>
exec::task<R> keepAlive([[maybe_unused]] std::shared_ptr<Owner> owner,
                        exec::task<R> task)
{
    co_return co_await std::move(task);
}

} // namespace utils
} // namespace pldm
