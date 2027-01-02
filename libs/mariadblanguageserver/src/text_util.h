/*
 * Copyright (c) 2026, MariaDB plc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2.0,
 * as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,  but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See
 * the GNU General Public License, version 2.0, for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA
 */

#ifndef MDBLS_TEXT_UTIL_H_
#define MDBLS_TEXT_UTIL_H_

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Case helpers for SQL keywords and names.  They use <cctype>, so they fold
// ASCII letters only in the "C" locale, which the server never changes.
// Private to the library.
namespace mdbls {

inline bool iequals(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  }
  return true;
}

inline std::string lower(std::string_view s) {
  std::string out(s);
  for (auto &c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

inline std::string upper(std::string_view s) {
  std::string out(s);
  for (auto &c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return out;
}

inline bool istarts_with(std::string_view s, std::string_view prefix) {
  return s.size() >= prefix.size() && iequals(s.substr(0, prefix.size()), prefix);
}

// Whether `needle` occurs in `hay`, ignoring case.  Searches with memchr for
// the first character's two cases, so a long text costs little.
inline bool icontains(std::string_view hay, std::string_view needle) {
  if (needle.empty()) return true;
  if (hay.size() < needle.size()) return false;
  const int lo = std::tolower(static_cast<unsigned char>(needle[0]));
  const int up = std::toupper(static_cast<unsigned char>(needle[0]));
  const char *p = hay.data();
  const char *end = hay.data() + hay.size() - needle.size() + 1;
  while (p < end) {
    const void *a = std::memchr(p, lo, static_cast<size_t>(end - p));
    const void *b = lo == up ? nullptr : std::memchr(p, up, static_cast<size_t>(end - p));
    const char *hit = static_cast<const char *>(a == nullptr ? b : b == nullptr ? a : std::min(a, b));
    if (hit == nullptr) return false;
    if (iequals(std::string_view(hit, needle.size()), needle)) return true;
    p = hit + 1;
  }
  return false;
}

// SQL with each run of blanks as one space, and none at either end. What is
// quoted stays as written, since its blanks are part of the value or the name.
// A line comment keeps the line break that ends it, or it would take in the
// SQL after it.
inline std::string collapse(std::string_view s, bool backslash_escapes = true) {
  const auto blank = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
  const auto at = [&](size_t i) { return i < s.size() ? s[i] : '\0'; };
  std::string out;
  char gap = '\0';  // what to write before the next character
  bool in_comment = false;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (blank(c)) {
      if (gap == '\0' && !out.empty()) gap = ' ';
      continue;
    }
    if (gap != '\0') out.push_back(gap);
    gap = '\0';
    if (in_comment) {
      out.push_back(c);
      if (c == '*' && at(i + 1) == '/') {
        out.push_back(s[++i]);
        in_comment = false;
      }
    } else if (c == '\'' || c == '"' || c == '`') {
      // A doubled quote reads as the end of one string and the start of another.
      size_t end = i + 1;
      while (end < s.size() && s[end] != c) end += s[end] == '\\' && c != '`' && backslash_escapes ? 2 : 1;
      end = std::min(end, s.size() - 1);
      out.append(s.substr(i, end - i + 1));
      i = end;
    } else if (c == '#' || (c == '-' && at(i + 1) == '-' &&
                            (i + 2 >= s.size() || static_cast<unsigned char>(s[i + 2]) <= ' '))) {
      size_t end = std::min(s.find('\n', i), s.size());
      const size_t next = end;
      while (blank(s[end - 1])) --end;
      out.append(s.substr(i, end - i));
      if (next < s.size()) gap = '\n';
      i = next - 1;
    } else if (c == '/' && at(i + 1) == '*' && at(i + 2) != '!' && !(at(i + 2) == 'M' && at(i + 3) == '!')) {
      out.append("/*");
      ++i;
      in_comment = true;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

// `s` without blanks at either end.
inline std::string_view trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

// `name`, "name" (ANSI_QUOTES) and plain names, without their quotes:
// `a``b` -> a`b.
inline std::string unquote_identifier(std::string_view s) {
  if (s.size() >= 2 && (s.front() == '`' || s.front() == '"') && s.back() == s.front()) {
    const char q = s.front();
    std::string out;
    for (size_t i = 1; i + 1 < s.size(); ++i) {
      out.push_back(s[i]);
      if (s[i] == q && i + 2 < s.size() && s[i + 1] == q) ++i;  // doubled quote
    }
    return out;
  }
  return std::string(s);
}

// `v` joined with ", ".
inline std::string join(const std::vector<std::string> &v, std::string_view sep = ", ") {
  std::string out;
  for (const auto &x : v) {
    if (!out.empty()) out += sep;
    out += x;
  }
  return out;
}

// %XX decoding; nullopt for a '%' not followed by two hex digits.
inline std::optional<std::string> percent_decode(std::string_view s) {
  auto hex = [](char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '%') {
      out.push_back(s[i]);
      continue;
    }
    if (i + 2 >= s.size() || hex(s[i + 1]) < 0 || hex(s[i + 2]) < 0) return std::nullopt;
    out.push_back(static_cast<char>(hex(s[i + 1]) * 16 + hex(s[i + 2])));
    i += 2;
  }
  return out;
}

// The value of a quoted string token ('a\'b', "a""b") as the lexer reads it:
// quotes removed, doubled quotes and, unless NO_BACKSLASH_ESCAPES, backslash
// escapes resolved.  \% and \_ stay as they are, for LIKE.
inline std::string string_literal_value(std::string_view tok, bool backslash_escapes) {
  if (tok.size() < 2) return std::string(tok);
  const char q = tok.front();
  std::string out;
  for (size_t i = 1; i + 1 < tok.size(); ++i) {
    const char c = tok[i];
    if (c == q && i + 2 < tok.size() && tok[i + 1] == q) {
      out.push_back(q);
      ++i;
    } else if (c == '\\' && backslash_escapes && i + 2 < tok.size()) {
      const char e = tok[++i];
      switch (e) {  // the server's escape_string_for_mysql() inverse
        case '0': out.push_back('\0'); break;
        case 'b': out.push_back('\b'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'Z': out.push_back('\032'); break;
        case '%':
        case '_':
          out.push_back('\\');
          out.push_back(e);
          break;
        default: out.push_back(e); break;
      }
    } else {
      out.push_back(c);
    }
  }
  return out;
}

// The bytes a hex or bit token spells (0x41, X'41', 0b101, b'101'),
// left-padded to whole bytes as the lexer reads them; nullopt for any other
// token.
inline std::optional<std::string> hex_literal_bytes(std::string_view tok) {
  std::string_view digits;
  int bits = 0;
  if (tok.size() > 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) {
    digits = tok.substr(2);
    bits = 4;
  } else if (tok.size() > 2 && tok[0] == '0' && (tok[1] == 'b' || tok[1] == 'B')) {
    digits = tok.substr(2);
    bits = 1;
  } else if (tok.size() >= 3 && tok[1] == '\'' && tok.back() == '\'') {
    if (tok[0] == 'x' || tok[0] == 'X') {
      bits = 4;
    } else if (tok[0] == 'b' || tok[0] == 'B') {
      bits = 1;
    } else {
      return std::nullopt;
    }
    digits = tok.substr(2, tok.size() - 3);
  } else {
    return std::nullopt;
  }
  const size_t per_byte = static_cast<size_t>(8 / bits);
  std::string padded((per_byte - digits.size() % per_byte) % per_byte, '0');
  padded += digits;
  std::string out;
  for (size_t i = 0; i < padded.size(); i += per_byte) {
    unsigned v = 0;
    for (size_t j = 0; j < per_byte; ++j) {
      const char d = static_cast<char>(std::tolower(static_cast<unsigned char>(padded[i + j])));
      const int x = d >= '0' && d <= '9' ? d - '0' : d >= 'a' && d <= 'f' ? d - 'a' + 10 : -1;
      if (x < 0 || x >= (1 << bits)) return std::nullopt;
      v = (v << bits) | static_cast<unsigned>(x);
    }
    out.push_back(static_cast<char>(v));
  }
  return out;
}

// Percent-encodes everything but RFC 3986's unreserved characters and `keep`.
inline std::string percent_encode(std::string_view s, std::string_view keep = {}) {
  static const char *hex = "0123456789ABCDEF";
  std::string out;
  for (const char ch : s) {
    const auto c = static_cast<unsigned char>(ch);
    if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~' ||
        keep.find(ch) != std::string_view::npos) {
      out.push_back(ch);
    } else {
      out.push_back('%');
      out.push_back(hex[c >> 4]);
      out.push_back(hex[c & 15]);
    }
  }
  return out;
}

// `text` starts with `word`, ignoring case, and no letter or digit follows.
inline bool starts_with_word(std::string_view text, std::string_view word) {
  if (text.size() < word.size() || !iequals(text.substr(0, word.size()), word)) return false;
  return text.size() == word.size() || !std::isalnum(static_cast<unsigned char>(text[word.size()]));
}

// The first `n` words of a statement, upper-cased, past blanks and
// comments, and the openers of executable comments (`/*!NNNNN`, `/*M!`),
// whose text runs.  Fewer at the first thing that is not a word, or a
// comment that does not end.
inline std::vector<std::string> statement_head_words(std::string_view s, size_t n) {
  std::vector<std::string> out;
  size_t i = 0;
  while (out.size() < n) {
    for (;;) {
      while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
      if (s.substr(i, 3) == "/*!" || s.substr(i, 4) == "/*M!") {
        i += s[i + 2] == 'M' ? 4 : 3;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
      } else if (s.substr(i, 2) == "/*") {
        const auto e = s.find("*/", i + 2);
        if (e == std::string_view::npos) return out;
        i = e + 2;
      } else if (s.substr(i, 1) == "#" || s.substr(i, 2) == "--") {
        const auto e = s.find('\n', i);
        if (e == std::string_view::npos) return out;
        i = e + 1;
      } else {
        break;
      }
    }
    size_t j = i;
    while (j < s.size() && std::isalpha(static_cast<unsigned char>(s[j]))) ++j;
    if (j == i) break;
    out.push_back(upper(s.substr(i, j - i)));
    i = j;
  }
  return out;
}

// Case-insensitive order, without lower-casing copies.
struct Iless {
  bool operator()(std::string_view a, std::string_view b) const {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
      return std::tolower(static_cast<unsigned char>(x)) < std::tolower(static_cast<unsigned char>(y));
    });
  }
};

// Characters, not bytes, of UTF-8 text.
inline size_t char_count(std::string_view text) {
  return static_cast<size_t>(std::count_if(text.begin(), text.end(), [](char ch) {
    return (static_cast<unsigned char>(ch) & 0xC0) != 0x80;
  }));
}

// A line that holds only a comment.  An executable comment (`/*!40101 SET
// ... */;`, `/*M!...*/`) is a statement, not a comment.
inline bool is_comment_line(std::string_view line) {
  const auto t = trim(line);
  if (t.starts_with("/*!") || t.starts_with("/*M!")) return false;
  return t.substr(0, 2) == "--" || t.substr(0, 1) == "#" || t.substr(0, 2) == "/*" || t.substr(0, 1) == "*";
}

// The start of an MSM section's marker line: `-- MSM Section 150: ...`.
inline constexpr std::string_view k_msm_marker = "-- MSM Section ";

// An MSM section's marker line, by the banner grammar of msm_plugin's
// docs/script-format.md: `-- MSM Section <id>: <title>` at column 0, <id>
// exactly three digits, the title the rest of the line trimmed (may be
// empty, so the `:` may end the line).  Also the line of a breakout header,
// which has no `-- ###` lines around it.
struct Msm_marker {
  std::string_view id;
  std::string_view title;
};
inline std::optional<Msm_marker> msm_marker(std::string_view line) {
  if (!line.starts_with(k_msm_marker)) return std::nullopt;
  const std::string_view rest = line.substr(k_msm_marker.size());
  if (rest.size() < 4 || rest[3] != ':') return std::nullopt;
  for (size_t i = 0; i < 3; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(rest[i]))) return std::nullopt;
  }
  if (rest.size() > 4 && rest[4] != ' ' && rest[4] != '\t' && rest[4] != '\r') return std::nullopt;
  return Msm_marker{rest.substr(0, 3), trim(rest.substr(4))};
}
// Whether `line` (from its column 0) is an MSM section's marker line.
inline bool is_msm_marker(std::string_view line) { return msm_marker(line).has_value(); }

// The start of the line holding `offset`.
inline uint32_t line_begin(std::string_view text, uint32_t offset) {
  while (offset > 0 && text[offset - 1] != '\n') --offset;
  return offset;
}

// The end of the line holding `p`: where its line break (`\n` or `\r\n`)
// starts.
inline uint32_t line_end(std::string_view text, uint32_t p) {
  while (p < text.size() && text[p] != '\n') ++p;
  if (p < text.size() && p > 0 && text[p - 1] == '\r') --p;
  return p;
}

// Past the line break at `p` (which line_end() gave), if there is one.
inline uint32_t past_line_break(std::string_view text, uint32_t p) {
  if (p < text.size() && text[p] == '\r') ++p;
  if (p < text.size() && text[p] == '\n') ++p;
  return p;
}

// The blanks the line holding `offset` starts with.
inline std::string_view indentation(std::string_view text, uint32_t offset) {
  const uint32_t b = line_begin(text, offset);
  uint32_t e = b;
  while (e < text.size() && (text[e] == ' ' || text[e] == '\t')) ++e;
  return text.substr(b, e - b);
}

// The line break `text` uses: "\r\n" when it has one, else "\n".
inline std::string_view eol_of(std::string_view text) {
  return text.find("\r\n") != std::string_view::npos ? "\r\n" : "\n";
}

}  // namespace mdbls

#endif  // MDBLS_TEXT_UTIL_H_
