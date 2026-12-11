#include "command_handler.hpp"
#include "resp.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cctype>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace command_handler {

namespace {

struct Entry {
    std::string value;
    int64_t expiry;
};

struct Waiter {
    std::condition_variable cv;
    std::vector<std::string> keys;
    std::vector<std::string> result;
};

std::mutex store_mutex;

std::unordered_map<std::string, Entry> kv_store;

std::unordered_map<std::string, std::vector<std::string>> list_store;

std::unordered_map<std::string, std::deque<Waiter*>> waiters;

int64_t current_time_ms() {
    using namespace std::chrono;

    return duration_cast<milliseconds>(
        system_clock::now().time_since_epoch()
    ).count();
}

std::string to_upper(std::string s) {
    std::transform(
        s.begin(),
        s.end(),
        s.begin(),
        [](unsigned char c) {
            return static_cast<char>(std::toupper(c));
        }
    );

    return s;
}

// Caller must hold store_mutex.
void remove_waiter(Waiter* waiter) {
    for (const auto& key : waiter->keys) {
        auto it = waiters.find(key);

        if (it == waiters.end()) {
            continue;
        }

        auto& queue = it->second;

        queue.erase(
            std::remove(queue.begin(), queue.end(), waiter),
            queue.end()
        );

        if (queue.empty()) {
            waiters.erase(it);
        }
    }
}

// Caller must hold store_mutex.
void serve_waiters(const std::string& key) {
    auto list_it = list_store.find(key);
    auto waiter_it = waiters.find(key);

    if (list_it == list_store.end() || waiter_it == waiters.end()) {
        return;
    }

    auto& list = list_it->second;
    auto& queue = waiter_it->second;

    while (!list.empty() && !queue.empty()) {
        Waiter* waiter = queue.front();

        remove_waiter(waiter);

        waiter->result = {key, list.front()};

        list.erase(list.begin());

        waiter->cv.notify_one();

        // remove_waiter may have erased this key's queue.
        waiter_it = waiters.find(key);

        if (waiter_it == waiters.end()) {
            break;
        }
    }
}

} // namespace

std::string execute(const std::vector<std::string>& args) {
    if (args.empty()) {
        return resp::error("ERR empty command");
    }

    const std::string cmd = to_upper(args[0]);

    // Commands that don't access shared storage.
    if (cmd == "PING") {
        return args.size() > 1
            ? resp::bulk_string(args[1])
            : resp::simple_string("PONG");
    }

    if (cmd == "ECHO") {
        if (args.size() != 2) {
            return resp::error("ERR wrong number of arguments");
        }

        return resp::bulk_string(args[1]);
    }

    // All storage operations are protected by this mutex.
    std::unique_lock<std::mutex> lock(store_mutex);

    // SET key value [PX milliseconds | EX seconds]
    if (cmd == "SET") {
        if (args.size() != 3 && args.size() != 5) {
            return resp::error("ERR wrong number of arguments");
        }

        int64_t expiry = -1;

        if (args.size() == 5) {
            const std::string option = to_upper(args[3]);

            if (option != "PX" && option != "EX") {
                return resp::error("ERR Syntax error");
            }

            try {
                int64_t duration = std::stoll(args[4]);

                if (duration <= 0) {
                    return resp::error(
                        "ERR invalid expire time in 'set' command"
                    );
                }

                if (option == "EX") {
                    if (duration > INT64_MAX / 1000) {
                        return resp::error(
                            "ERR invalid expire time in 'set' command"
                        );
                    }

                    duration *= 1000;
                }

                const int64_t now = current_time_ms();

                if (duration > INT64_MAX - now) {
                    return resp::error(
                        "ERR invalid expire time in 'set' command"
                    );
                }

                expiry = now + duration;

            } catch (...) {
                return resp::error(
                    "ERR invalid expire time in 'set' command"
                );
            }
        }

        kv_store[args[1]] = {args[2], expiry};

        return resp::simple_string("OK");
    }

    // GET key
    if (cmd == "GET") {
        if (args.size() != 2) {
            return resp::error("ERR wrong number of arguments");
        }

        auto it = kv_store.find(args[1]);

        if (it == kv_store.end()) {
            return resp::null_bulk_string();
        }

        if (it->second.expiry != -1 &&
            current_time_ms() >= it->second.expiry) {

            kv_store.erase(it);

            return resp::null_bulk_string();
        }

        return resp::bulk_string(it->second.value);
    }

    // RPUSH key element [element ...]
    if (cmd == "RPUSH") {
        if (args.size() < 3) {
            return resp::error("ERR wrong number of arguments");
        }

        auto& list = list_store[args[1]];

        for (size_t i = 2; i < args.size(); ++i) {
            list.push_back(args[i]);
        }

        const auto size = static_cast<long long>(list.size());

        serve_waiters(args[1]);

        return resp::integer_result(size);
    }

    // LPUSH key element [element ...]
    if (cmd == "LPUSH") {
        if (args.size() < 3) {
            return resp::error("ERR wrong number of arguments");
        }

        auto& list = list_store[args[1]];

        for (size_t i = 2; i < args.size(); ++i) {
            list.insert(list.begin(), args[i]);
        }

        const auto size = static_cast<long long>(list.size());

        serve_waiters(args[1]);

        return resp::integer_result(size);
    }

    // LRANGE key start stop
    if (cmd == "LRANGE") {
        if (args.size() != 4) {
            return resp::error(
                "ERR wrong number of arguments for 'lrange' command"
            );
        }

        auto it = list_store.find(args[1]);

        if (it == list_store.end()) {
            return resp::empty_array();
        }

        long long start;
        long long stop;

        try {
            start = std::stoll(args[2]);
            stop = std::stoll(args[3]);
        } catch (...) {
            return resp::error(
                "ERR value is not an integer or out of range"
            );
        }

        const auto& list = it->second;
        const long long n = static_cast<long long>(list.size());

        if (start < 0) {
            start += n;
        }

        if (stop < 0) {
            stop += n;
        }

        if (start < 0) {
            start = 0;
        }

        if (stop >= n) {
            stop = n - 1;
        }

        if (start > stop || start >= n) {
            return resp::empty_array();
        }

        std::vector<std::string> slice(
            list.begin() + start,
            list.begin() + stop + 1
        );

        return resp::bulk_array(slice);
    }

    // LLEN key
    if (cmd == "LLEN") {
        if (args.size() != 2) {
            return resp::error(
                "ERR wrong number of arguments for 'llen' command"
            );
        }

        auto it = list_store.find(args[1]);

        if (it == list_store.end()) {
            return resp::integer_result(0);
        }

        return resp::integer_result(
            static_cast<long long>(it->second.size())
        );
    }

    // LPOP key [count]
    if (cmd == "LPOP") {
        if (args.size() != 2 && args.size() != 3) {
            return resp::error(
                "ERR wrong number of arguments for 'lpop' command"
            );
        }

        long long count = 1;

        if (args.size() == 3) {
            try {
                count = std::stoll(args[2]);
            } catch (...) {
                return resp::error(
                    "ERR value is not an integer or out of range"
                );
            }

            if (count < 0) {
                return resp::error(
                    "ERR value is out of range, must be positive"
                );
            }
        }

        auto it = list_store.find(args[1]);

        if (it == list_store.end() || it->second.empty()) {
            return resp::null_bulk_string();
        }

        auto& list = it->second;

        if (args.size() == 3) {
            const auto n = std::min(
                static_cast<size_t>(count),
                list.size()
            );

            std::vector<std::string> result(
                list.begin(),
                list.begin() + n
            );

            list.erase(list.begin(), list.begin() + n);

            return resp::bulk_array(result);
        }

        std::string value = list.front();

        list.erase(list.begin());

        return resp::bulk_string(value);
    }

    // BLPOP key [key ...] timeout
    if (cmd == "BLPOP") {
        if (args.size() < 3) {
            return resp::error(
                "ERR wrong number of arguments for 'blpop' command"
            );
        }

        double timeout;

        try {
            timeout = std::stod(args.back());
        } catch (...) {
            return resp::error(
                "ERR timeout is not a float or out of range"
            );
        }

        if (!std::isfinite(timeout) || timeout < 0 || timeout > 1e9) {
            return resp::error(
                "ERR timeout is not a float or out of range"
            );
        }

        Waiter waiter;

        waiter.keys.assign(
            args.begin() + 1,
            args.end() - 1
        );

        // Check whether an element is already available.
        for (const auto& key : waiter.keys) {
            auto it = list_store.find(key);

            if (it != list_store.end() && !it->second.empty()) {
                std::string value = it->second.front();

                it->second.erase(it->second.begin());

                return resp::bulk_array({key, value});
            }
        }

        // Register this client as a waiter for each requested key.
        for (const auto& key : waiter.keys) {
            waiters[key].push_back(&waiter);
        }

        auto served = [&waiter] {
            return !waiter.result.empty();
        };

        if (timeout == 0) {
            waiter.cv.wait(lock, served);
        } else if (!waiter.cv.wait_for(
                       lock,
                       std::chrono::duration<double>(timeout),
                       served
                   )) {

            remove_waiter(&waiter);

            return "*-1\r\n";
        }

        return resp::bulk_array(waiter.result);
    }

    if(cmd == "TYPE") {
        if(args.size() != 2) {
            return resp::error("ERR wrong number of arguments for 'type' command");
        }

        string key = args[1];

        auto it = kv_store.find(key);

        if(it == kv_store.end()) {
            return resp::simple_string("none");
        }

        return resp::simple_string("string");
    }

    return resp::error("ERR unknown command " + args[0]);
}

} // namespace command_handler