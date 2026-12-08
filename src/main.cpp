#include "resp.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctype.h>
#include <iostream>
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

unordered_map<string, vector<string>> list_store;

unordered_map<string, Entry> store;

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

    store[args[1]] = {args[2], expiry};

    return resp::simple_string("OK");
  }
  if (cmd == "GET") {
    if (args.size() != 2) {
      return resp::error("ERR wrong number of arguments");
    }

    auto it = store.find(args[1]);

    if (it == store.end()) {
      return resp::null_bulk_string();
    }
    // Check if the key has an expiry.
    if (it->second.expiry != -1) {

      // Check whether the expiry time has passed.
      if (current_time_ms() >= it->second.expiry) {
        store.erase(it);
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
    return resp::integer_result(static_cast<long long>(list.size()));
  }
  if (cmd == "LPUSH") {
    if (args.size() < 3) {
      return resp::error("ERR wrong number of arguments");
    }
    auto &list = list_store[args[1]];
    for (size_t i = 2; i < args.size(); ++i) {
      list.insert(list.begin(), args[i]);
    }
    return resp::integer_result(static_cast<long long>(list.size()));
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
    if (args.size() < 2) {
      return resp::error("ERR wrong number of aguments of 'lpop command'");
    }
    int count = 1;
    auto it = list_store.find(args[1]);
    if (it == list_store.end() || it->second.size() == 0)
      return resp::null_bulk_string();

    if (args.size() > 2) {
      count = stoi(args[2]);
      vector<string> res;
      while (count--) {
        string value = it->second[0];

        it->second.erase(it->second.begin());

         res.push_back(value);
      }

      return resp::bulk_array(res);
    }

      string value = it->second[0];

      it->second.erase(it->second.begin());

      return resp::bulk_string(value);
  }

  return resp::error("ERR unknown Command " + args[0] + "\n");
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
