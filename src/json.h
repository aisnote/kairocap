#pragma once
#include <map>
#include <string>
#include <vector>

namespace sc {

// Small JSON reader for the recorder's own files (session.json, *.jsonl).
class JVal {
 public:
  enum Type { kNull, kBool, kNum, kStr, kArr, kObj };
  Type type = kNull;
  bool b = false;
  double n = 0;
  std::string s;
  std::vector<JVal> arr;
  std::map<std::string, JVal> obj;

  const JVal& operator[](const std::string& k) const {
    static const JVal null;
    auto it = obj.find(k);
    return it == obj.end() ? null : it->second;
  }
  const JVal& At(size_t i) const {
    static const JVal null;
    return i < arr.size() ? arr[i] : null;
  }
  size_t Size() const { return arr.size(); }
  bool IsNull() const { return type == kNull; }
  double Num(double def = 0) const { return type == kNum ? n : def; }
  bool Bool(bool def = false) const { return type == kBool ? b : def; }
  std::string Str(const std::string& def = std::string()) const { return type == kStr ? s : def; }
};

bool ParseJson(const std::string& text, JVal* out);

}  // namespace sc
