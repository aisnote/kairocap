#include "json.h"

#include <cstdlib>
#include <cstring>

namespace sc {
namespace {

struct Parser {
  const char* p;
  const char* e;

  void Ws() {
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
  }
  bool Lit(const char* w) {
    size_t n = strlen(w);
    if (static_cast<size_t>(e - p) < n || memcmp(p, w, n) != 0) return false;
    p += n;
    return true;
  }
  static void PutUtf8(std::string& o, unsigned cp) {
    if (cp < 0x80) {
      o += static_cast<char>(cp);
    } else if (cp < 0x800) {
      o += static_cast<char>(0xC0 | (cp >> 6));
      o += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      o += static_cast<char>(0xE0 | (cp >> 12));
      o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      o += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
      o += static_cast<char>(0xF0 | (cp >> 18));
      o += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      o += static_cast<char>(0x80 | (cp & 0x3F));
    }
  }
  bool Hex4(unsigned* v) {
    if (e - p < 4) return false;
    unsigned r = 0;
    for (int i = 0; i < 4; ++i) {
      char c = *p++;
      r <<= 4;
      if (c >= '0' && c <= '9') r |= c - '0';
      else if (c >= 'a' && c <= 'f') r |= c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') r |= c - 'A' + 10;
      else return false;
    }
    *v = r;
    return true;
  }
  bool String(std::string& o) {
    if (p >= e || *p != '"') return false;
    ++p;
    while (p < e && *p != '"') {
      char c = *p++;
      if (c != '\\') {
        o += c;
        continue;
      }
      if (p >= e) return false;
      char x = *p++;
      switch (x) {
        case '"': o += '"'; break;
        case '\\': o += '\\'; break;
        case '/': o += '/'; break;
        case 'b': o += '\b'; break;
        case 'f': o += '\f'; break;
        case 'n': o += '\n'; break;
        case 'r': o += '\r'; break;
        case 't': o += '\t'; break;
        case 'u': {
          unsigned cp;
          if (!Hex4(&cp)) return false;
          if (cp >= 0xD800 && cp < 0xDC00 && e - p >= 6 && p[0] == '\\' && p[1] == 'u') {
            p += 2;
            unsigned lo;
            if (!Hex4(&lo)) return false;
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          }
          PutUtf8(o, cp);
          break;
        }
        default: return false;
      }
    }
    if (p >= e) return false;
    ++p;
    return true;
  }
  bool Value(JVal& v, int depth) {
    if (depth > 64) return false;
    Ws();
    if (p >= e) return false;
    switch (*p) {
      case '{': {
        ++p;
        v.type = JVal::kObj;
        Ws();
        if (p < e && *p == '}') {
          ++p;
          return true;
        }
        for (;;) {
          Ws();
          std::string k;
          if (!String(k)) return false;
          Ws();
          if (p >= e || *p != ':') return false;
          ++p;
          if (!Value(v.obj[k], depth + 1)) return false;
          Ws();
          if (p < e && *p == ',') {
            ++p;
            continue;
          }
          if (p < e && *p == '}') {
            ++p;
            return true;
          }
          return false;
        }
      }
      case '[': {
        ++p;
        v.type = JVal::kArr;
        Ws();
        if (p < e && *p == ']') {
          ++p;
          return true;
        }
        for (;;) {
          v.arr.emplace_back();
          if (!Value(v.arr.back(), depth + 1)) return false;
          Ws();
          if (p < e && *p == ',') {
            ++p;
            continue;
          }
          if (p < e && *p == ']') {
            ++p;
            return true;
          }
          return false;
        }
      }
      case '"':
        v.type = JVal::kStr;
        return String(v.s);
      case 't':
        v.type = JVal::kBool;
        v.b = true;
        return Lit("true");
      case 'f':
        v.type = JVal::kBool;
        return Lit("false");
      case 'n':
        return Lit("null");
      default: {
        char* end = nullptr;
        std::string num;
        while (p < e && (strchr("+-0123456789.eE", *p) != nullptr)) num += *p++;
        if (num.empty()) return false;
        v.type = JVal::kNum;
        v.n = strtod(num.c_str(), &end);
        return end && *end == '\0';
      }
    }
  }
};

}  // namespace

bool ParseJson(const std::string& text, JVal* out) {
  Parser ps{text.data(), text.data() + text.size()};
  *out = JVal();
  if (!ps.Value(*out, 0)) return false;
  ps.Ws();
  return ps.p == ps.e;
}

}  // namespace sc
