// task_queue.cpp — TaskQueue implementation (Layer 5 Heartbeat)
//
// Worker thread lifecycle:
//   1. Constructor spawns worker jthread via workerLoop()
//   2. Worker blocks on condition_variable until a task arrives or stop is requested
//   3. Destructor signals stop, wakes the worker, and joins the thread

#include "heartbeat/TaskQueue.hpp"

#include "logging/Logger.hpp"

namespace pulse::heartbeat
{

// ---------------------------------------------------------------------------
// Constructor — spawn worker thread
// ---------------------------------------------------------------------------
TaskQueue::TaskQueue()
    : m_worker([this](std::stop_token stoken) { this->workerLoop(stoken); })
{
    m_running.store(true, std::memory_order_release);
    PULSE_LOG_INFO("heartbeat", "TaskQueue worker thread started");
}

// ---------------------------------------------------------------------------
// Destructor — signal stop and join
// ---------------------------------------------------------------------------
TaskQueue::~TaskQueue()
{
    stop();
}

// ---------------------------------------------------------------------------
// stop — explicitly stop the worker thread before destructor
// ---------------------------------------------------------------------------
void TaskQueue::stop()
{
    if (!m_running.load(std::memory_order_acquire))
    {
        return;
    }

    // 1. Signal the worker to stop while holding m_mutex. The worker checks
    //    stoken.stop_requested() inside the condition_variable predicate under
    //    the same lock; setting the stop state outside the lock would let the
    //    worker see false and then go to sleep after our notify (lost wakeup),
    //    hanging join().
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_worker.request_stop();
    }

    // 2. Wake the worker if it is already blocked on the condition variable
    m_cv.notify_one();

    // 3. Join the worker thread (blocks until currently-executing task finishes)
    if (m_worker.joinable())
    {
        m_worker.join();
    }

    m_running.store(false, std::memory_order_release);
    PULSE_LOG_INFO("heartbeat", "TaskQueue worker thread stopped");
}

// ---------------------------------------------------------------------------
// enqueue — push a task onto the queue
//
// High-priority tasks are inserted at the front of the deque;
// normal-priority tasks are appended at the back.
// ---------------------------------------------------------------------------
void TaskQueue::enqueue(TaskFn fn, TaskPriority priority)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        Task task{ std::move(fn), priority };
        if (TaskPriority::High == priority)
        {
            m_queue.push_front(std::move(task));
        }
        else
        {
            m_queue.push_back(std::move(task));
        }
    }
    m_cv.notify_one();
}

// ---------------------------------------------------------------------------
// pendingCount — thread-safe read of queue size
// ---------------------------------------------------------------------------
std::size_t TaskQueue::pendingCount() const
{
    std::lock_guard<std::mutex> lock(const_cast<std::mutex &>(m_mutex));
    return m_queue.size();
}

// ---------------------------------------------------------------------------
// running — whether the worker thread is active
// ---------------------------------------------------------------------------
bool TaskQueue::running() const
{
    return m_running.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// workerLoop — main loop for the dedicated worker thread
//
// Execution flow:
//   1. Acquire mutex and wait on condition_variable
//   2. On wake: check stop_token → if stop requested, exit loop
//   3. Dequeue front task (if queue is non-empty)
//   4. Release mutex before executing the task
//   5. Execute task inside try/catch — log any exceptions
//   6. Loop back to step 1
// ---------------------------------------------------------------------------
void TaskQueue::workerLoop(std::stop_token stoken)
{
    while (!stoken.stop_requested())
    {
        Task task;

        // 1. Wait for a task or stop signal
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [&stoken, this]
            {
                return stoken.stop_requested() || !m_queue.empty();
            });

            // 2. Check stop request after waking
            if (stoken.stop_requested())
            {
                break;
            }

            // 3. Dequeue the front task
            if (m_queue.empty())
            {
                continue; // Spurious wakeup
            }
            task = std::move(m_queue.front());
            m_queue.pop_front();
        }
        // 4. Mutex released — execute the task without holding the lock

        // 5. Execute with exception safety — worker must never crash
        if (task.fn)
        {
            try
            {
                task.fn();
            }
            catch (const std::exception &e)
            {
                PULSE_LOG_ERROR("heartbeat", "TaskQueue: task threw exception: {}", e.what());
            }
            catch (...)
            {
                PULSE_LOG_ERROR("heartbeat", "TaskQueue: task threw unknown exception");
            }
        }
    }
}

} // namespace pulse::heartbeat
