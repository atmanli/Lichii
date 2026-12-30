// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <memory>

#include "common/common_types.h"
#include "common/thread_worker.h"

namespace Kernel {

class KernelCore;
class KThread;
class KWorkerTask;

class KWorkerTaskManager final {
public:
    enum class WorkerType : u32 {
        Exit,
        Count,
    };

    KWorkerTaskManager();

    static void AddTask(KernelCore& kernel, WorkerType type, KWorkerTask* task);

    /// Closes the calling host thread's KThread on the worker. It must be the last thing the thread
    /// does with the kernel. If it closed its own last reference, it would still wait for locks
    /// with a KThread that is already free, and that a new thread can get.
    ///
    /// Joining the thread doesn't wait for this: `running` is released once it is done. The
    /// kernel's shutdown waits for it for at most 5 s; after that the kernel stays up. A thread
    /// that ends after the shutdown is closed against a kernel that was already reset, or against
    /// that of the next boot.
    static void CloseHostThread(KernelCore& kernel, KThread* thread, std::shared_ptr<void> running);

    /// Waits for at most `limit`. Returns whether the tasks are done.
    bool WaitForTasks(std::chrono::nanoseconds limit) {
        return m_waiting_thread.WaitForRequestsFor(limit);
    }

private:
    void AddTask(KernelCore& kernel, KWorkerTask* task);

private:
    Common::ThreadWorker m_waiting_thread;
};

} // namespace Kernel
