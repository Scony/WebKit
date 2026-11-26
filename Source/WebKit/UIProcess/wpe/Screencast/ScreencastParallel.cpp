/*
 * Copyright (C) 2026 Igalia S.L.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "ScreencastParallel.h"

#include <atomic>
#include <wtf/Condition.h>
#include <wtf/Deque.h>
#include <wtf/Lock.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/NumberOfCores.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Threading.h>
#include <wtf/Vector.h>

namespace WebKit {

namespace {

// State of one parallelFor() call. Every participant holds a reference, so it
// stays alive until the last one is done with it. The caller only waits for the
// iterations to be completed, not for workers to pick the job up: workers busy
// with other jobs find it fully claimed later and leave it untouched.
class Job final : public ThreadSafeRefCounted<Job> {
public:
    static Ref<Job> create(size_t iterations, const Function<void(size_t)>& function)
    {
        return adoptRef(*new Job(iterations, function));
    }

    void run()
    {
        size_t index;
        while ((index = m_nextIndex++) < m_iterations) {
            m_function(index);
            if (++m_completedIterations == m_iterations) {
                Locker locker { m_lock };
                m_condition.notifyAll();
            }
        }
    }

    void waitForCompletion()
    {
        Locker locker { m_lock };
        m_condition.wait(m_lock, [this] {
            return m_completedIterations == m_iterations;
        });
    }

private:
    Job(size_t iterations, const Function<void(size_t)>& function)
        : m_iterations(iterations)
        , m_function(function)
    {
    }

    const size_t m_iterations;
    // Only called for claimed iterations, all of which complete before the caller returns.
    const Function<void(size_t)>& m_function;
    std::atomic<size_t> m_nextIndex { 0 };
    std::atomic<size_t> m_completedIterations { 0 };
    Lock m_lock;
    Condition m_condition;
};

class ThreadPool {
public:
    ThreadPool()
    {
        // The calling thread participates as well.
        unsigned workerCount = std::max(1, WTF::numberOfProcessorCores()) - 1;
        for (unsigned i = 0; i < workerCount; ++i) {
            m_workers.append(Thread::create("Screencast worker"_s, [this] {
                threadBody();
            }));
        }
    }

    size_t workerCount() const { return m_workers.size(); }

    void dispatch(Ref<Job>&& job)
    {
        Locker locker { m_lock };
        m_queue.append(WTF::move(job));
        m_condition.notifyOne();
    }

private:
    [[noreturn]] void threadBody()
    {
        while (true) {
            RefPtr<Job> job;
            {
                Locker locker { m_lock };
                m_condition.wait(m_lock, [this] {
                    assertIsHeld(m_lock);
                    return !m_queue.isEmpty();
                });
                job = m_queue.takeFirst();
            }
            job->run();
        }
    }

    Lock m_lock;
    Condition m_condition;
    Deque<Ref<Job>> m_queue WTF_GUARDED_BY_LOCK(m_lock);
    Vector<Ref<Thread>> m_workers;
};

} // namespace

void screencastParallelFor(size_t iterations, const Function<void(size_t)>& function)
{
    if (!iterations)
        return;

    if (iterations == 1) {
        function(0);
        return;
    }

    static NeverDestroyed<ThreadPool> threadPool;
    size_t workerCount = std::min(iterations - 1, threadPool->workerCount());
    Ref job = Job::create(iterations, function);
    for (size_t i = 0; i < workerCount; ++i)
        threadPool->dispatch(job.copyRef());
    job->run();
    job->waitForCompletion();
}

} // namespace WebKit
