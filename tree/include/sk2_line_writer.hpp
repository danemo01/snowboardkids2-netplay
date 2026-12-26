#pragma once

// Lines for a file, written by a thread of their own.
//
// The session's per-tick log used to be written by the tick thread (a buffered write, flushed about once a second). A disk
// that takes its time, or a virus scanner that looks at every write, then cost a tick: on a player's PC two ticks were
// 120 ms late in "the step after the tick". With this the tick thread only hands a finished line over (a lock held for a
// push into a queue); the writer thread hands the lines to the sink, which writes and flushes. A sink that blocks makes the
// queue grow, never the tick wait; the queue is bounded, a line that does not fit is dropped and counted. close() hands
// everything queued to the sink before it returns: nothing is lost at a clean end.
//
// Header-only; nothing here knows what a line means.

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace sk2 {

class LineWriter {
public:
    // Called on the writer's thread only, with one or more whole lines.
    using Sink = std::function<void(const std::string& lines)>;

    explicit LineWriter(Sink sink, std::size_t capacity = 8192) : sink_(std::move(sink)), capacity_(capacity), thread_([this] { run(); }) {}
    ~LineWriter() { close(); }
    LineWriter(const LineWriter&) = delete;
    LineWriter& operator=(const LineWriter&) = delete;

    // Queues one line (with its newline). Never waits for the sink. False: not queued (the queue is full: dropped and
    // counted; or the writer is closed).
    bool line(std::string&& text) {
        {
            std::lock_guard<std::mutex> guard(lock_);
            if (closed_) return false;
            if (queue_.size() >= capacity_) {
                ++dropped_;
                return false;
            }
            queue_.push_back(std::move(text));
            if (queue_.size() > queued_max_) queued_max_ = queue_.size();
        }
        wake_.notify_one();
        return true;
    }
    // Everything queued, then `last` (which is queued whatever the capacity), goes to the sink; then the thread ends.
    // Idempotent; the first call decides the last line.
    void close(std::string last = {}) {
        {
            std::lock_guard<std::mutex> guard(lock_);
            if (!closed_ && !last.empty()) queue_.push_back(std::move(last));
            closed_ = true;
        }
        wake_.notify_one();
        std::lock_guard<std::mutex> guard(join_lock_);
        if (thread_.joinable()) thread_.join();
    }
    std::uint64_t dropped() const {
        std::lock_guard<std::mutex> guard(lock_);
        return dropped_;
    }
    std::uint64_t written() const { // lines handed to the sink so far
        std::lock_guard<std::mutex> guard(lock_);
        return written_;
    }
    std::size_t queued_max() const { // the most lines waiting at once
        std::lock_guard<std::mutex> guard(lock_);
        return queued_max_;
    }

private:
    void run() {
        std::unique_lock<std::mutex> lock(lock_);
        for (;;) {
            wake_.wait(lock, [this] { return closed_ || !queue_.empty(); });
            if (queue_.empty()) return; // closed, and nothing left
            std::string batch;
            std::uint64_t count = 0;
            for (; !queue_.empty(); queue_.pop_front(), ++count) batch += queue_.front();
            lock.unlock();
            sink_(batch); // may take as long as it likes: nobody waits for it but close()
            lock.lock();
            written_ += count;
        }
    }

    Sink sink_;
    const std::size_t capacity_;
    mutable std::mutex lock_;
    std::mutex join_lock_;
    std::condition_variable wake_;
    std::deque<std::string> queue_;
    bool closed_ = false;
    std::uint64_t dropped_ = 0, written_ = 0;
    std::size_t queued_max_ = 0;
    std::thread thread_; // last: it runs as soon as it exists
};

} // namespace sk2
