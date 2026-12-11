#include "resp.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <ctype.h>
#include <iostream>
#include <mutex>
#include <netdb.h>
#include <string>
#include <sys/socket.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

struct Entry {
  string value;
  int64_t expiry;
};

int64_t current_time_ms() {
  using namespace chrono;

  return duration_cast<milliseconds>(system_clock::now().time_since_epoch())
      .count();
}

std::mutex store_mutex; // guards list_store and kv_store

unordered_map<string, vector<string>> list_store;

unordered_map<string, Entry> kv_store;

// One per client blocked in BLPOP. All fields are guarded by store_mutex.
struct Waiter {
  std::condition_variable cv;
  vector<string> keys;
  vector<string> result; // {key, value} once served
};

// For each key, blocked clients in arrival order.
unordered_map<string, deque<Waiter *>> waiters;

// Caller must hold store_mutex.
static void remove_waiter(Waiter *w) {
  for (const auto &key : w->keys) {
    auto &q = waiters[key];
    q.erase(std::remove(q.begin(), q.end(), w), q.end());
  }
}

// Hand elements to the longest-waiting clients. Caller must hold store_mutex.
static void serve_waiters(const string &key) {
  auto &list = list_store[key];
  auto &q = waiters[key];
  while (!list.empty() && !q.empty()) {
    Waiter *w = q.front();
    remove_waiter(w);
    w->result = {key, list.front()};
    list.erase(list.begin());
    w->cv.notify_one();
  }
}

static string to_upper(string s) {
  transform(s.begin(), s.end(), s.begin(),
            [](unsigned char c) { return toupper(c); });
  return s;
}

static string execute(vector<string> &args) {
  if (args.empty()) {
    return resp::error("ERR empty command");
  }
  string cmd = to_upper(args[0]);
  if (cmd == "PING") {
    return args.size() > 1 ? resp::bulk_string(args[1])
                           : resp::simple_string("PONG");
  }
  if (cmd == "ECHO") {
    if (args.size() != 2) {
      return resp::error("ERR wrong number of arguments");
    }
    return resp::bulk_string(args[1]);
  }

  // Everything below may touch the shared stores.
  std::unique_lock<std::mutex> lock(store_mutex);

  if (cmd == "SET") {
    if (args.size() != 3 && args.size() != 5) {
      return resp::error("ERR wrong number of arguments");
    }

    int64_t expiry = -1;

    if (args.size() == 5) {
      string option = to_upper(args[3]);

      if (option != "PX" && option != "EX") {
        return resp::error("ERR Syntax error");
      }

      if (option == "PX") {
        try {
          int64_t milliseconds = stoll(args[4]);

          if (milliseconds <= 0) {
            return resp::error("ERR invalid expire time in 'set' command");
          }

          expiry = current_time_ms() + milliseconds;

        } catch (...) {
          return resp::error("ERR invalid expire time in 'set' command");
        }
      } else {
        try {
          int64_t seconds = stoll(args[4]);

          if (seconds <= 0) {
            return resp::error("ERR invalid expire time in 'set' command");
          }
          int64_t milliseconds = seconds * 1000;
          expiry = current_time_ms() + milliseconds;

        } catch (...) {
          return resp::error("ERR invalid expire time in 'set' command");
        }
      }
    }

    kv_store[args[1]] = {args[2], expiry};

    return resp::simple_string("OK");
  }
  if (cmd == "GET") {
    if (args.size() != 2) {
      return resp::error("ERR wrong number of arguments");
    }

    auto it = kv_store.find(args[1]);

    if (it == kv_store.end()) {
      return resp::null_bulk_string();
    }
    // Check if the key has an expiry.
    if (it->second.expiry != -1) {

      // Check whether the expiry time has passed.
      if (current_time_ms() >= it->second.expiry) {
        kv_store.erase(it);
        return resp::null_bulk_string();
      }
    }
    return resp::bulk_string(it->second.value);
  }
  if (cmd == "RPUSH") {
    if (args.size() < 3) {
      return resp::error("ERR wrong number of arguments");
    }
    auto &list = list_store[args[1]];
    for (size_t i = 2; i < args.size(); ++i) {
      list.push_back(args[i]);
    }
    auto size = static_cast<long long>(list.size());
    serve_waiters(args[1]);
    return resp::integer_result(size);
  }
  if (cmd == "LPUSH") {
    if (args.size() < 3) {
      return resp::error("ERR wrong number of arguments");
    }
    auto &list = list_store[args[1]];
    for (size_t i = 2; i < args.size(); ++i) {
      list.insert(list.begin(), args[i]);
    }
    auto size = static_cast<long long>(list.size());
    serve_waiters(args[1]);
    return resp::integer_result(size);
  }
  if (cmd == "LRANGE") {
    if (args.size() != 4) {
      return resp::error("ERR wrong number of arguments for 'lrange' command");
    }

    auto it = list_store.find(args[1]);
    if (it == list_store.end()) {
      return resp::empty_array();
    }

    long long start, stop;
    try {
      start = stoll(args[2]);
      stop = stoll(args[3]);
    } catch (...) {
      return resp::error("ERR value is not an integer or out of range");
    }

    const auto &list = it->second;
    long long n = static_cast<long long>(list.size());

    if (start < 0)
      start += n;
    if (stop < 0)
      stop += n;
    if (start < 0)
      start = 0;
    if (stop >= n)
      stop = n - 1; // clamp to the last valid index

    if (start > stop || start >= n) {
      return resp::empty_array();
    }

    vector<string> slice(list.begin() + start, list.begin() + stop + 1);
    return resp::bulk_array(slice);
  }
  if (cmd == "LLEN") {
    if (args.size() != 2) {
      return resp::error("ERR wrong number of arguments for 'llen' command");
    }

    auto it = list_store.find(args[1]);
    if (it == list_store.end()) {
      return resp::integer_result(0);
    }

    return resp::integer_result(it->second.size());
  }
  if (cmd == "LPOP") {
    if (args.size() != 2 && args.size() != 3) {
      return resp::error("ERR wrong number of arguments for 'lpop' command");
    }

    long long count = 1;
    if (args.size() == 3) {
      try {
        count = stoll(args[2]);
      } catch (...) {
        return resp::error("ERR value is not an integer or out of range");
      }
      if (count < 0) {
        return resp::error("ERR value is out of range, must be positive");
      }
    }

    auto it = list_store.find(args[1]);
    if (it == list_store.end() || it->second.empty()) {
      return resp::null_bulk_string();
    }

    auto &list = it->second;

    if (args.size() == 3) {
      auto n = min(static_cast<size_t>(count), list.size());
      vector<string> res(list.begin(), list.begin() + n);
      list.erase(list.begin(), list.begin() + n);
      return resp::bulk_array(res);
    }

    string value = list.front();
    list.erase(list.begin());
    return resp::bulk_string(value);
  }

  if (cmd == "BLPOP") {
    if (args.size() < 3) {
      return resp::error("ERR wrong number of arguments for 'blpop' command");
    }

    double timeout;
    try {
      timeout = stod(args.back());
    } catch (...) {
      return resp::error("ERR timeout is not a float or out of range");
    }
    if (!std::isfinite(timeout) || timeout < 0 || timeout > 1e9) {
      return resp::error("ERR timeout is not a float or out of range");
    }

    Waiter w;
    w.keys.assign(args.begin() + 1, args.end() - 1);

    // Data already available: return it without blocking.
    for (const auto &key : w.keys) {
      auto it = list_store.find(key);
      if (it != list_store.end() && !it->second.empty()) {
        string value = it->second.front();
        it->second.erase(it->second.begin());
        return resp::bulk_array({key, value});
      }
    }

    for (const auto &key : w.keys) {
      waiters[key].push_back(&w);
    }

    // wait() releases the mutex while sleeping and re-locks it on wake.
    auto served = [&w] { return !w.result.empty(); };
    if (timeout == 0) {
      w.cv.wait(lock, served);
    } else if (!w.cv.wait_for(lock, std::chrono::duration<double>(timeout),
                              served)) {
      remove_waiter(&w);
      return "*-1\r\n"; // null array
    }
    return resp::bulk_array(w.result);
  }

  return resp::error("ERR unknown command " + args[0]);
}

void handle_client(int client_fd) {
  char chunk[4096];
  std::string buffer; // accumulates bytes, since TCP can split/merge messages

  while (true) {
    ssize_t n = recv(client_fd, chunk, sizeof(chunk), 0);
    if (n <= 0)
      break;
    buffer.append(chunk, n);

    // Process every complete command currently in the buffer (handles
    // pipelining)
    while (true) {
      auto result = resp::parse_command(buffer);

      if (result.status == resp::ParseStatus::Incomplete)
        break;

      if (result.status == resp::ParseStatus::Error) {
        std::string err = resp::error("ERR protocol error");
        send(client_fd, err.data(), err.size(), 0);
        close(client_fd);
        return;
      }

      std::string reply = execute(result.args);
      send(client_fd, reply.data(), reply.size(), 0);
      buffer.erase(0, result.consumed);
    }
  }

  close(client_fd);
}

int main(int argc, char **argv) {

  cout << unitbuf;
  cerr << unitbuf;

  int server_fd = socket(AF_INET, SOCK_STREAM, 0);

  if (server_fd < 0) {
    cerr << "Failed to create server socket\n";
    return 1;
  }

  int reuse = 1;

  if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) <
      0) {
    cerr << "setsockopt failed\n";
    return 1;
  }

  struct sockaddr_in server_addr{};

  server_addr.sin_family = AF_INET;
  server_addr.sin_addr.s_addr = INADDR_ANY;
  server_addr.sin_port = htons(6379);

  if (::bind(server_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) !=
      0) {
    cerr << "Failed to bind to port 6379\n";
    return 1;
  }

  int connection_backlog = 5;

  if (listen(server_fd, connection_backlog) != 0) {
    cerr << "listen failed\n";
    return 1;
  }

  cout << "Redis server listening on port 6379\n";

  while (true) {

    struct sockaddr_in client_addr{};
    socklen_t client_addr_len = sizeof(client_addr);

    int client_fd =
        accept(server_fd, (struct sockaddr *)&client_addr, &client_addr_len);

    if (client_fd < 0) {
      cerr << "Failed to accept client\n";
      continue;
    }

    cout << "Client connected\n";

    // Create a separate thread for every client.
    thread client_thread(handle_client, client_fd);

    // Allow the thread to execute independently.
    client_thread.detach();
  }

  close(server_fd);

  return 0;
}
