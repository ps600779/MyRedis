#pragma once
#include <cstddef>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

using namespace std;

namespace resp {

enum class ParseStatus { Ok, Incomplete, Error };

struct ParseResult {
  ParseStatus status;
  vector<string> args; // {"ECHO", "hey"}
  size_t consumed = 0; // bytes consumed
};

inline bool read_line(const string &buf, size_t pos, string &line,
                      size_t &next) {
  size_t end = buf.find("\r\n", pos);
  if (end == string::npos)
    return false;
  line = buf.substr(pos, end - pos);
  next = end + 2;
  return true;
}

inline ParseResult parse_command(string &buf) {
  ParseResult res{ParseStatus::Incomplete, {}, 0};
  if (buf.empty()) {
    return res;
  }

  if (buf[0] != '*') {
    res.status = ParseStatus::Error;
    return res;
  }

  string line;
  size_t pos = 0, next = 0;

  if (!read_line(buf, pos, line, next))
    return res;

  long count;

  try {
    count = stol(line.substr(1));
  } catch (...) {
    res.status = ParseStatus::Error;
    return res;
  }

  if (count < 0) {
    res.status = ParseStatus::Error;
    return res;
  }

  pos = next;

  vector<string> args;

  for (long i = 0; i < count; i++) {

    if (pos >= buf.size()) {
      return res;
    }

    if (buf[pos] != '$') {
      res.status = ParseStatus::Error;
      return res;
    }

    if (!read_line(buf, pos, line, next))
      return res;

    long len;
    try {
      len = stol(line.substr(1));
    } catch (...) {
      res.status = ParseStatus::Error;
      return res;
    }
    if (len < 0) {
      res.status = ParseStatus::Error;
      return res;
    }
    pos = next;

    if (buf.size() < pos + len + 2) {
      return res;
    }

    args.emplace_back(buf.substr(pos, len));
    pos += len + 2;
  }

  res.status = ParseStatus::Ok;
  res.args = std::move(args);
  res.consumed = pos;

  return res;
}

inline string simple_string(const string &s) { return "+" + s + "\r\n"; }
inline string error(const string &s) { return "-" + s + "\r\n"; }
inline string bulk_string(const string &s) {
  return "$" + to_string(s.size()) + "\r\n" + s + "\r\n";
}
inline string null_bulk_string() { return "$-1\r\n"; }
inline string integer_result(long long n) {
  return ":" + to_string(n) + "\r\n";
}

inline string bulk_array(const vector<string> &items) {
  string out = "*" + to_string(items.size()) + "\r\n";
  for (const auto &item : items) {
    out += bulk_string(item);
  }
  return out;
}

inline string raw_array(const vector<string> &encoded_items) {
  string out = "*" + to_string(encoded_items.size()) + "\r\n";
  for (const auto &e : encoded_items) {
    out += e;
  }
  return out;
}

inline string empty_array() { return "*0\r\n"; }
inline string null_array() { return "*-1\r\n"; }

} // namespace resp
