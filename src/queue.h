// SPDX-License-Identifier: GPL-3.0-or-later
// Bounded blocking queue + pipeline stage thread helper.
#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace atscrx {

template <class T>
class BoundedQueue {
public:
    explicit BoundedQueue(size_t cap) : cap_(cap) {}
    // Blocks while full. Returns false if the queue was closed.
    bool push(T&& v) {
        std::unique_lock<std::mutex> lk(m_);
        not_full_.wait(lk, [&] { return q_.size() < cap_ || closed_; });
        if (closed_) return false;
        q_.push_back(std::move(v));
        not_empty_.notify_one();
        return true;
    }
    // Blocks while empty. Returns false when closed and drained.
    bool pop(T& v) {
        std::unique_lock<std::mutex> lk(m_);
        not_empty_.wait(lk, [&] { return !q_.empty() || closed_; });
        if (q_.empty()) return false;
        v = std::move(q_.front());
        q_.pop_front();
        if (q_.empty()) drained_.notify_all();
        not_full_.notify_one();
        return true;
    }
    void close() {
        std::lock_guard<std::mutex> lk(m_);
        closed_ = true;
        not_empty_.notify_all();
        not_full_.notify_all();
    }
    size_t size() {
        std::lock_guard<std::mutex> lk(m_);
        return q_.size();
    }

private:
    size_t cap_;
    std::deque<T> q_;
    bool closed_ = false;
    std::mutex m_;
    std::condition_variable not_empty_, not_full_, drained_;
};

// A worker thread consuming items from a queue with a handler.
template <class T>
class Stage {
public:
    Stage(size_t cap, std::function<void(T&)> fn) : q_(cap), fn_(std::move(fn)) {
        th_ = std::thread([this] {
            T v;
            while (q_.pop(v)) fn_(v);
        });
    }
    ~Stage() { finish(); }
    bool push(T&& v) { return q_.push(std::move(v)); }
    // Close the input and wait until everything queued has been handled.
    void finish() {
        q_.close();
        if (th_.joinable()) th_.join();
    }

private:
    BoundedQueue<T> q_;
    std::function<void(T&)> fn_;
    std::thread th_;
};

}  // namespace atscrx
