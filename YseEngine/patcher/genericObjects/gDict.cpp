#include "gDict.h"
#include "../math/gExprEval.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"
#include "../patcherImplementation.h"

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace YSE::PATCHER;
#define className gDict

namespace {

  // The separator, and its length, without spelling `2` anywhere.
  constexpr std::size_t kSeparatorLength = sizeof(kDictPathSeparator) - 1;
  constexpr std::size_t kReferenceLength = sizeof(kDictReferenceWord) - 1;

  // Reads the key path at `offset`, leaving `offset` on the first character
  // after it. False when there is no path there. No allocation — the caller
  // works with the slice rather than with a copy of it.
  bool ReadPath(const std::string& text, std::size_t& offset, std::size_t& begin,
                std::size_t& length) {
    std::size_t i = offset;
    while (i < text.size() && IsSelectorSeparator(text[i]))
      i++;
    if (i >= text.size()) return false;
    begin = i;
    while (i < text.size() && !IsSelectorSeparator(text[i]))
      i++;
    length = i - begin;
    offset = i;
    return true;
  }

  // ─── value typing, on the way into JSON ─────────────────────────────────────
  //
  // Control thread only (DictToJson is). The token has already been agreed to
  // be a whole finite number by ReadNumericToken; what is left is to spell it
  // as JSON without going through the float the patcher classified it with.
  // `strtod` / `strtoll` rather than that float because a stored "0.1" must come
  // back as 0.1 rather than as the double nearest to the float nearest to 0.1,
  // and an integer past 2^24 must not be rounded on the way through.
  nlohmann::json TokenToJson(const char* text, std::size_t length) {
    float number = 0.f;
    if (!ReadNumericToken(text, length, number)) {
      return nlohmann::json(std::string(text, length));
    }
    const std::string token(text, length);
    if (TokenLooksLikeFloat(text, length)) {
      return nlohmann::json(std::strtod(token.c_str(), nullptr));
    }
    return nlohmann::json(static_cast<std::int64_t>(std::strtoll(token.c_str(), nullptr, 10)));
  }

  // A stored value is list text. One token becomes the scalar it spells, several
  // become an array of those, and nothing at all becomes an empty string — which
  // is what `set <key>` with no value stored.
  nlohmann::json ValueToJson(const std::string& value) {
    std::size_t begin = 0;
    std::size_t i = 0;
    int tokens = 0;
    std::size_t firstBegin = 0;
    std::size_t firstLength = 0;

    // One pass to count, so the single-token case never builds an array.
    while (i < value.size()) {
      while (i < value.size() && IsSelectorSeparator(value[i]))
        i++;
      if (i >= value.size()) break;
      begin = i;
      while (i < value.size() && !IsSelectorSeparator(value[i]))
        i++;
      if (tokens == 0) {
        firstBegin = begin;
        firstLength = i - begin;
      }
      tokens++;
    }

    if (tokens == 0) return nlohmann::json(std::string());
    if (tokens == 1) return TokenToJson(value.c_str() + firstBegin, firstLength);

    nlohmann::json list = nlohmann::json::array();
    i = 0;
    while (i < value.size()) {
      while (i < value.size() && IsSelectorSeparator(value[i]))
        i++;
      if (i >= value.size()) break;
      begin = i;
      while (i < value.size() && !IsSelectorSeparator(value[i]))
        i++;
      list.push_back(TokenToJson(value.c_str() + begin, i - begin));
    }
    return list;
  }

  // ─── value typing, on the way back out of JSON ──────────────────────────────

  void AppendScalarText(const nlohmann::json::value_type& value, std::string& out) {
    if (value.is_null()) return;
    if (value.is_string()) {
      out += value.get<std::string>();
      return;
    }
    if (value.is_boolean()) {
      out += value.get<bool>() ? '1' : '0';
      return;
    }
    if (value.is_number_integer() || value.is_number_unsigned()) {
      out += std::to_string(value.get<std::int64_t>());
      return;
    }
    // A real, spelled the way JSON spells it — so a stored "120." comes back as
    // "120.0". The same number, and stable from the second round trip on.
    out += value.dump();
  }

  void JsonLeafText(const nlohmann::json::value_type& value, std::string& out) {
    out.clear();
    if (!value.is_array()) {
      AppendScalarText(value, out);
      return;
    }
    for (const auto& element : value) {
      // A nested array or object inside an array has no list-text spelling;
      // dropping it keeps the rest of the list readable.
      if (element.is_array() || element.is_object()) continue;
      if (!out.empty()) out += ' ';
      AppendScalarText(element, out);
    }
  }

  // Walk a nested document, writing one flat "a::b::c" entry per leaf.
  void FlattenJson(const nlohmann::json::value_type& node, std::string& path, dictStore& store) {
    for (auto it = node.begin(); it != node.end(); ++it) {
      const std::size_t mark = path.size();
      if (!path.empty()) path += kDictPathSeparator;
      path += it.key();

      if (it->is_object()) {
        FlattenJson(*it, path, store);
      } else {
        std::string text;
        JsonLeafText(*it, text);
        // Over-long paths and values are dropped and the rest of the document
        // still loads — .coll's rule for an over-long record.
        DictStoreAt(store, path.c_str(), path.size(), text.c_str(), text.size());
      }
      path.resize(mark);
    }
  }

  // The leaf a flat "a::b::c" path names in a nested document, or nullptr when
  // the document holds no leaf there. Used to store entries in a given order
  // (issue #1243); a member whose own name contains "::" is not reachable this
  // way, and FlattenJson's pass after the ordered one still stores it.
  const nlohmann::json::value_type* FindLeaf(const nlohmann::json::value_type& root,
                                             const std::string& path) {
    const nlohmann::json::value_type* node = &root;
    std::size_t at = 0;
    while (true) {
      if (!node->is_object()) return nullptr;
      const std::size_t separator = path.find(kDictPathSeparator, at);
      const std::string segment =
          (separator == std::string::npos) ? path.substr(at) : path.substr(at, separator - at);
      const auto child = node->find(segment);
      if (child == node->end()) return nullptr;
      if (separator == std::string::npos) return child->is_object() ? nullptr : &*child;
      node = &*child;
      at = separator + kSeparatorLength;
    }
  }

  // ─── key order, read from the text (issue #1243) ────────────────────────────
  //
  // A recursive walk over a document nlohmann has already accepted, so it only
  // has to find where tokens end, not judge them. Keys are decoded by handing
  // the quoted token to nlohmann, which is what makes a key with escapes come
  // out exactly as the parsed document spells it.
  class PathOrderWalker {
  public:
    PathOrderWalker(const char* text, std::size_t length, std::vector<std::string>& paths)
      : at(text), end(text + length), out(paths) {}

    bool Run() {
      SkipSpace();
      if (!Object(true)) return false;
      SkipSpace();
      return at == end;
    }

  private:
    const char* at;
    const char* end;
    std::vector<std::string>& out;
    std::string path;

    void SkipSpace() {
      while (at < end && (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r'))
        at++;
    }

    // Leaves `at` past the closing quote. `decoded`, when given, receives the
    // string's value.
    bool String(std::string* decoded) {
      if (at >= end || *at != '"') return false;
      const char* begin = at++;
      while (at < end && *at != '"') {
        if (*at == '\\') at++;
        at++;
      }
      if (at >= end) return false;
      at++;
      if (decoded != nullptr) {
        const nlohmann::json key = nlohmann::json::parse(begin, at, nullptr, false);
        if (!key.is_string()) return false;
        *decoded = key.get<std::string>();
      }
      return true;
    }

    bool Array() {
      at++; // '['
      SkipSpace();
      if (at < end && *at == ']') {
        at++;
        return true;
      }
      while (true) {
        SkipSpace();
        if (!Value()) return false;
        SkipSpace();
        if (at >= end) return false;
        if (*at == ']') {
          at++;
          return true;
        }
        if (*at != ',') return false;
        at++;
      }
    }

    // Any value, recording nothing — an object inside an array is not a
    // dictionary path, FlattenJson's reading.
    bool Value() {
      if (at >= end) return false;
      if (*at == '{') return Object(false);
      if (*at == '[') return Array();
      if (*at == '"') return String(nullptr);
      while (at < end && *at != ',' && *at != '}' && *at != ']' && *at != ' ' && *at != '\t' &&
             *at != '\n' && *at != '\r')
        at++;
      return true;
    }

    bool Object(bool record) {
      if (at >= end || *at != '{') return false;
      at++;
      SkipSpace();
      if (at < end && *at == '}') {
        at++;
        return true;
      }
      std::string key;
      while (true) {
        SkipSpace();
        if (!String(record ? &key : nullptr)) return false;
        SkipSpace();
        if (at >= end || *at != ':') return false;
        at++;
        SkipSpace();
        if (at >= end) return false;

        if (record) {
          const std::size_t mark = path.size();
          if (!path.empty()) path += kDictPathSeparator;
          path += key;
          if (*at == '{') {
            if (!Object(true)) return false;
          } else {
            if (!Value()) return false;
            out.push_back(path);
          }
          path.resize(mark);
        } else if (!Value()) {
          return false;
        }

        SkipSpace();
        if (at >= end) return false;
        if (*at == '}') {
          at++;
          return true;
        }
        if (*at != ',') return false;
        at++;
      }
    }
  };

  // Doc strings, hoisted out of CONSTRUCT() because they are long enough that
  // the constructor stops being readable with them inline — .coll's arrangement.
  constexpr char kInletDoc[] =
      "'set <path> <value...>' stores a value, 'get <path>' sends one, 'delete <path>' removes "
      "one, 'clear' empties the dictionary, 'getsize' sends the entry count and 'getkeys' the "
      "top-level keys. A bang sends the reference out of outlet 1.";
  constexpr char kDataDoc[] =
      "The value a 'get' fetched: one number leaves as an int or a float, anything else as a "
      "list. Also the count from 'getsize' and the key list from 'getkeys'.";
  constexpr char kReferenceDoc[] =
      "'dictionary <name>' on a bang: the reference the other .dict objects accept. Silent for "
      "an unnamed dictionary.";
  constexpr char kMissDoc[] = "Bang when a 'get' names a path the dictionary does not hold.";

} // namespace

// ─── the store ────────────────────────────────────────────────────────────────

dictStore::dictStore() {
  // The whole table, taken here on the control thread. Nothing on a message
  // path ever resizes it or grows a string inside it, which is what makes a
  // store from a rendering graph allocation-free.
  entries.resize(MAX_ENTRIES);
  for (dictEntry& entry : entries) {
    entry.key.reserve(KEY_CAPACITY + 1);
    entry.value.reserve(VALUE_CAPACITY + 1);
  }
}

std::size_t dictStore::Make(void* store, const textMessage& change) {
  dictStore& dict = *static_cast<dictStore*>(store);
  switch (change.what) {
  case SET: {
    const auto pathLength = static_cast<std::size_t>(change.number);
    const auto valueBegin = static_cast<std::size_t>(change.second);
    return DictStoreAt(dict, change.text, pathLength, change.text + valueBegin,
                       change.length - valueBegin)
               ? 0
               : 1;
  }
  case ERASE: {
    const std::size_t at = DictFind(dict, change.text, change.length);
    if (at >= dict.count) return 1;
    DictEraseAt(dict, at);
    return 0;
  }
  default: {
    // The rows keep their reserved storage; only the live count is dropped, so a
    // clear cannot be what makes the next store allocate.
    for (std::size_t i = 0; i < dict.count; i++) {
      dict.entries[i].key.clear();
      dict.entries[i].value.clear();
    }
    dict.count = 0;
    std::size_t refused = 0;
    for (std::size_t at = 0; at < change.length;) {
      dictPackEntry entry;
      std::memcpy(&entry, change.text + at, sizeof entry);
      at += sizeof entry;
      if (!DictStoreAt(dict, change.text + at, entry.keyLength, change.text + at + entry.keyLength,
                       entry.valueLength)) {
        refused++;
      }
      at += static_cast<std::size_t>(entry.keyLength) + entry.valueLength;
    }
    return refused;
  }
  }
}

std::size_t YSE::PATCHER::DictFind(const dictStore& store, const char* key, std::size_t keyLength) {
  for (std::size_t i = 0; i < store.count; i++) {
    const dictEntry& entry = store.entries[i];
    if (entry.key.size() != keyLength) continue;
    if (std::memcmp(entry.key.data(), key, keyLength) == 0) return i;
  }
  return store.count;
}

bool YSE::PATCHER::DictStoreAt(dictStore& store, const char* key, std::size_t keyLength,
                               const char* value, std::size_t valueLength) {
  if (keyLength == 0 || keyLength > dictStore::KEY_CAPACITY) return false;
  if (valueLength > dictStore::VALUE_CAPACITY) return false;

  const std::size_t at = DictFind(store, key, keyLength);
  if (at < store.count) {
    // Replacing keeps the entry where it is, so storage order — which is what
    // `getkeys` and a JSON dump report — is the order paths were first written.
    store.entries[at].value.assign(value, valueLength);
    return true;
  }

  if (store.count >= dictStore::MAX_ENTRIES) return false;
  store.entries[store.count].key.assign(key, keyLength);
  store.entries[store.count].value.assign(value, valueLength);
  store.count++;
  return true;
}

void YSE::PATCHER::DictEraseAt(dictStore& store, std::size_t position) {
  if (position >= store.count) return;
  for (std::size_t i = position + 1; i < store.count; i++) {
    store.entries[i - 1].key.assign(store.entries[i].key);
    store.entries[i - 1].value.assign(store.entries[i].value);
  }
  store.count--;
  store.entries[store.count].key.clear();
  store.entries[store.count].value.clear();
}

bool YSE::PATCHER::DictReferenceNames(const char* text, std::size_t length,
                                      const std::string& name) {
  if (name.empty()) return false;
  if (length != kReferenceLength + 1 + name.size()) return false;
  if (std::memcmp(text, kDictReferenceWord, kReferenceLength) != 0) return false;
  if (text[kReferenceLength] != ' ') return false;
  return std::memcmp(text + kReferenceLength + 1, name.data(), name.size()) == 0;
}

// ─── JSON, the nesting half of the design ─────────────────────────────────────

void YSE::PATCHER::DictToJson(const dictStore& store, nlohmann::json::value_type& out) {
  out = nlohmann::json::object();

  for (std::size_t i = 0; i < store.count; i++) {
    const std::string& key = store.entries[i].key;
    nlohmann::json::value_type* node = &out;
    std::size_t at = 0;

    while (true) {
      const std::size_t separator = key.find(kDictPathSeparator, at);
      const std::string segment =
          (separator == std::string::npos) ? key.substr(at) : key.substr(at, separator - at);
      // An empty segment ("a::", "::b") is not a path this store can express as
      // JSON, so the entry is skipped rather than producing an unnamed member.
      if (segment.empty()) break;

      if (separator == std::string::npos) {
        // A leaf whose name is already a sub-tree — "a" stored beside "a::b" —
        // is skipped rather than destroying the sub-tree. Storage order decides
        // which of the two wins, which is .coll's rule for a duplicate address.
        const auto existing = node->find(segment);
        if (existing == node->end() || !existing->is_object()) {
          (*node)[segment] = ValueToJson(store.entries[i].value);
        }
        break;
      }

      nlohmann::json::value_type& child = (*node)[segment];
      if (child.is_null()) child = nlohmann::json::object();
      // The mirror case: a branch whose name is already a leaf. Same rule.
      if (!child.is_object()) break;
      node = &child;
      at = separator + kSeparatorLength;
    }
  }
}

void YSE::PATCHER::DictFromJson(const nlohmann::json::value_type& in, dictStore& store,
                                const std::vector<std::string>* order) {
  store.count = 0;
  if (!in.is_object()) return;

  // The given order first (issue #1243): `in` walks alphabetically, so it can
  // only supply what the order list does not name. Storing the ordered entries
  // first also means a document past MAX_ENTRIES keeps its first-written
  // entries rather than its alphabetically-first ones.
  std::string text;
  if (order != nullptr) {
    for (const std::string& path : *order) {
      const nlohmann::json::value_type* leaf = FindLeaf(in, path);
      if (leaf == nullptr) continue;
      JsonLeafText(*leaf, text);
      DictStoreAt(store, path.c_str(), path.size(), text.c_str(), text.size());
    }
  }

  // Everything, in the document's order. An entry the ordered pass stored is
  // assigned the same value again where it already stands — DictStoreAt keeps a
  // replaced entry in place — so this pass only appends what was not named.
  std::string path;
  path.reserve(dictStore::KEY_CAPACITY + 1);
  FlattenJson(in, path, store);
}

bool YSE::PATCHER::DictJsonPathOrder(const char* text, std::size_t length,
                                     std::vector<std::string>& paths) {
  paths.clear();
  PathOrderWalker walker(text, length, paths);
  if (walker.Run()) return true;
  paths.clear();
  return false;
}

// ─── values, spelled as JSON on a message path ────────────────────────────────
//
// The RT-safe walk of the classifier DictToJson applies, shared by
// .dict.print's log emitter and .dict.serialize's message emitter — see the
// declarations in gDict.h for the whole contract. Bounded appends only, no
// allocation, no lock; every function reports whether the capacity margin cut
// anything.

namespace {

  // One bounded append. The -2 margin keeps the room a caller's structural
  // character (a comma, a closing brace) can always rely on — the emitters'
  // own margin, hoisted with them.
  bool JsonAppend(const char* text, std::size_t length, char* out, std::size_t& outLength,
                  std::size_t capacity) {
    if (outLength + length > capacity - 2) return false;
    std::memcpy(out + outLength, text, length);
    outLength += length;
    return true;
  }

} // namespace

bool YSE::PATCHER::DictAppendStringJson(const char* text, std::size_t length, char* out,
                                        std::size_t& outLength, std::size_t capacity) {
  if (outLength >= capacity - 2) return false;
  bool fit = true;
  out[outLength++] = '"';
  for (std::size_t s = 0; s < length; s++) {
    const char c = text[s];
    if (outLength >= capacity - 8) {
      fit = false;
      break;
    }
    switch (c) {
    case '"':
      out[outLength++] = '\\';
      out[outLength++] = '"';
      break;
    case '\\':
      out[outLength++] = '\\';
      out[outLength++] = '\\';
      break;
    case '\b':
      out[outLength++] = '\\';
      out[outLength++] = 'b';
      break;
    case '\f':
      out[outLength++] = '\\';
      out[outLength++] = 'f';
      break;
    case '\n':
      out[outLength++] = '\\';
      out[outLength++] = 'n';
      break;
    case '\r':
      out[outLength++] = '\\';
      out[outLength++] = 'r';
      break;
    case '\t':
      out[outLength++] = '\\';
      out[outLength++] = 't';
      break;
    default:
      if ((unsigned char)c < 0x20) {
        const char* hex = "0123456789abcdef";
        out[outLength++] = '\\';
        out[outLength++] = 'u';
        out[outLength++] = '0';
        out[outLength++] = '0';
        out[outLength++] = hex[((unsigned char)c >> 4) & 0xF];
        out[outLength++] = hex[(unsigned char)c & 0xF];
      } else {
        out[outLength++] = c;
      }
      break;
    }
  }
  if (outLength < capacity - 1) {
    out[outLength++] = '"';
  } else {
    fit = false;
  }
  return fit;
}

bool YSE::PATCHER::DictAppendTokenJson(const char* text, std::size_t length, char* out,
                                       std::size_t& outLength, std::size_t capacity) {
  float parsed = 0.f;
  if (!ReadNumericToken(text, length, parsed)) {
    return DictAppendStringJson(text, length, out, outLength, capacity);
  }

  // A token that is nothing but an optional sign and digits is an integer,
  // and it goes out as its own characters — arbitrary precision, no float
  // detour — normalised only where JSON demands it: no '+', no leading
  // zeros.
  std::size_t p = 0;
  bool negative = false;
  if (text[0] == '+' || text[0] == '-') {
    negative = (text[0] == '-');
    p = 1;
  }
  bool plainInt = p < length;
  for (std::size_t s = p; s < length; s++) {
    if (text[s] < '0' || text[s] > '9') {
      plainInt = false;
      break;
    }
  }
  if (plainInt) {
    while (p + 1 < length && text[p] == '0')
      p++;
    bool fit = true;
    if (negative) fit = JsonAppend("-", 1, out, outLength, capacity) && fit;
    return JsonAppend(text + p, length - p, out, outLength, capacity) && fit;
  }

  // Anything else the classifier accepted — "5.", ".5", "1e3" — is a float,
  // spelled by the patcher's own formatter, which is allocation-free and
  // locale-free where the C library is neither. Its one non-JSON habit is
  // the trailing point ("120."), which a single '0' repairs.
  char buffer[kExprValueTextMax];
  const int written = ExprFormatValue(ExprValue::Float(parsed), buffer, kExprValueTextMax);
  bool fit = JsonAppend(buffer, (std::size_t)written, out, outLength, capacity);
  if (written > 0 && buffer[written - 1] == '.') {
    fit = JsonAppend("0", 1, out, outLength, capacity) && fit;
  }
  return fit;
}

bool YSE::PATCHER::DictAppendValueJson(const std::string& value, char* out, std::size_t& outLength,
                                       std::size_t capacity, const char* separator,
                                       std::size_t separatorLength) {
  // A stored value is list text. One token becomes the scalar it spells,
  // several become an array of those, and nothing at all becomes an empty
  // string — which is what `set <key>` with no value stored. DictToJson's
  // classification, walked in place.
  std::size_t i = 0;
  int tokens = 0;
  std::size_t firstBegin = 0;
  std::size_t firstLength = 0;

  while (i < value.size()) {
    while (i < value.size() && IsSelectorSeparator(value[i]))
      i++;
    if (i >= value.size()) break;
    const std::size_t begin = i;
    while (i < value.size() && !IsSelectorSeparator(value[i]))
      i++;
    if (tokens == 0) {
      firstBegin = begin;
      firstLength = i - begin;
    }
    tokens++;
  }

  if (tokens == 0) {
    return JsonAppend("\"\"", 2, out, outLength, capacity);
  }
  if (tokens == 1) {
    return DictAppendTokenJson(value.c_str() + firstBegin, firstLength, out, outLength, capacity);
  }

  bool fit = JsonAppend("[", 1, out, outLength, capacity);
  i = 0;
  int emitted = 0;
  while (i < value.size()) {
    while (i < value.size() && IsSelectorSeparator(value[i]))
      i++;
    if (i >= value.size()) break;
    const std::size_t begin = i;
    while (i < value.size() && !IsSelectorSeparator(value[i]))
      i++;
    if (emitted > 0) fit = JsonAppend(separator, separatorLength, out, outLength, capacity) && fit;
    fit = DictAppendTokenJson(value.c_str() + begin, i - begin, out, outLength, capacity) && fit;
    emitted++;
  }
  return JsonAppend("]", 1, out, outLength, capacity) && fit;
}

// ─── the object ───────────────────────────────────────────────────────────────

CONSTRUCT() {
  // One inlet, as in Max. Everything the object does arrives here as a message
  // word, which is why there is no int or float handler: a bare number names
  // neither a key nor a command.
  ADD_IN_0;
  REG_BANG_IN(BangIn);
  REG_LIST_IN(ListIn);

  // ANY on the data outlet: what leaves it is an int, a float or a list
  // depending on what was stored. The reference outlet is always list text, and
  // the miss outlet is always a bang.
  ADD_OUT_ANY;
  ADD_OUT_LIST;
  ADD_OUT_BANG;

  ADD_PARAM(dictName);
  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  // A private store to start with, so `store` is never null and no message
  // handler needs a null check. Rebind() trades it for a shared one as soon as
  // there is both a name and a patcher to prefix it with.
  Rebind();
  RefreshReference();

  // gDict.h explains the design: a flat table of "::" paths, allocated whole
  // at construction and guarded by a try-lock, shared by name and resolved
  // once on the control thread because a cord carries a value, never an
  // identity.
  ADD_DESCRIPTION("A key/value store shared by name. Keys nest with '::' (voice::1::freq), a "
                  "value is any message, and the contents are saved with the patch. A bang sends "
                  "the reference 'dictionary <name>' that the other .dict objects take.");
  ADD_CATEGORY(pCategory::DICT);
  INLET_DOC(0, "in", kInletDoc, "at most 256 entries");
  OUTLET_DOC(0, "data", kDataDoc, "");
  OUTLET_DOC(1, "reference", kReferenceDoc, "");
  OUTLET_DOC(2, "miss", kMissDoc, "");
  PARAM_DOC("name", "",
            "The dictionary's name. Every .dict with this name in the patcher shares one "
            "dictionary. Empty gives this object a private dictionary. Cannot be changed while "
            "the patch runs.",
            "any identifier");
}

// A re-parse must not leave half of the previous configuration standing:
// Parameters::Set() calls this before parsing and returns early on an empty
// argument string, so this is the only thing that makes SetParams("") a real
// reset — dropping the shared name and going back to a private dictionary.
PARM_CLEAR() {
  dictName.clear();
  Rebind();
  RefreshReference();
}

PARM_PARSE() {
  Rebind();
  RefreshReference();
}

// `parent` is a patcherImplementation by construction (the patcher hands itself
// to every object via SetParent); the cast mirrors gValue's and gColl's.
void gDict::SetParent(pObject* newParent) {
  pObject::SetParent(newParent);
  Rebind();
}

void gDict::RefreshBinding() {
  Rebind();
}

void gDict::Rebind() {
  // No name, or no patcher to prefix it with, means no address — and no address
  // means a private dictionary. See the class documentation for why an unnamed
  // .dict does not pool on "patcher.<patcherName>.".
  std::string address;
  if (!dictName.empty() && parent != nullptr) {
    auto* p = static_cast<patcherImplementation*>(parent);
    address = p->ScopedAddress(dictName);
  }

  // Unchanged binding: keep the store, and with it everything in it. A live
  // SetParams that leaves the name alone must not empty the dictionary, and
  // neither must the second Rebind() a Set() makes (clear, then parse).
  if (store != nullptr && address == boundAddress) return;

  bool created = false;
  if (address.empty()) {
    store.Bind(std::make_shared<dictStore>(), parent);
  } else {
    store.Bind(AcquireNamedStore<dictStore>(address, created), parent);
  }
  boundAddress = address;
  // Only the first .dict on the store restores saved contents into it; one
  // joining an established name adopts what is there. "First .dict", not
  // "created the store": every .dict.* object acquires the store in its own
  // Rebind(), and ParseJSON builds objects in stored-ID order (#730), so a
  // .dict.serialize placed before the .dict would otherwise be the creator and
  // the saved contents would be skipped (issue #1250).
  createdStore = !store->holderClaimed.exchange(true, std::memory_order_acq_rel);
}

void gDict::RefreshReference() {
  reference.clear();
  if (dictName.empty()) return;
  reference.reserve(kReferenceLength + 1 + dictName.size());
  reference += kDictReferenceWord;
  reference += ' ';
  reference += dictName;
}

// ─── messages ─────────────────────────────────────────────────────────────────

BANG_IN(BangIn) {
  // The reference, and nothing else. Emitting the contents here would make a
  // bang mean two things and would hand a patch a dump it never asked for.
  if (reference.empty()) return;
  outputs[1].SendList(reference, thread);
}

LIST_IN(ListIn) {
  std::size_t argOffset = 0;

  if (MatchWord(value, "set", 3, argOffset)) {
    HandleSet(value, argOffset);
    return;
  }
  if (MatchWord(value, "get", 3, argOffset)) {
    HandleGet(value, argOffset, thread);
    return;
  }
  if (MatchWord(value, "delete", 6, argOffset)) {
    HandleDelete(value, argOffset);
    return;
  }
  if (value == "clear") {
    HandleClear();
    return;
  }
  if (value == "getsize") {
    HandleGetSize(thread);
    return;
  }
  if (value == "getkeys") {
    HandleGetKeys(thread);
    return;
  }
  // Everything else, including "set" with no path at all. Counted rather than
  // logged: this inlet may be the audio thread.
  Refuse();
}

void gDict::HandleSet(const std::string& text, std::size_t argOffset) {
  if (LeavesToSource(store)) return;
  std::size_t begin = 0;
  std::size_t length = 0;
  if (!ReadPath(text, argOffset, begin, length)) {
    Refuse();
    return;
  }

  // The rest of the message is the value, whitespace-trimmed at both ends, so
  // "set a 1 2 3" stores the list "1 2 3" and "set a" stores nothing at all.
  std::size_t valueBegin = argOffset;
  while (valueBegin < text.size() && IsSelectorSeparator(text[valueBegin]))
    valueBegin++;
  std::size_t valueEnd = text.size();
  while (valueEnd > valueBegin && IsSelectorSeparator(text[valueEnd - 1]))
    valueEnd--;

  Change({text.c_str() + begin, valueEnd - begin, 0, dictStore::SET, static_cast<int>(length), 0.f,
          nullptr, static_cast<int>(valueBegin - begin)});
}

void gDict::HandleGet(const std::string& text, std::size_t argOffset, YSE::THREAD thread) {
  std::size_t begin = 0;
  std::size_t length = 0;
  if (!ReadPath(text, argOffset, begin, length)) {
    Refuse();
    return;
  }

  bool found = false;
  {
    const dictStoreReader guard(store);
    if (!guard.Held()) {
      if (!turns.Again(*this)) Refuse();
      return;
    }
    const std::size_t at = DictFind(*store, text.c_str() + begin, length);
    if (at < store->count) {
      const std::string& stored = store->entries[at].value;
      fetchedLength = stored.size();
      std::memcpy(fetched, stored.data(), fetchedLength);
      fetched[fetchedLength] = '\0';
      found = true;
    }
  }

  // Outside the guard on purpose: the send runs the whole downstream graph,
  // which may well store into this same dictionary, and inside the guard that
  // would find the store busy.
  if (!found) {
    outputs[2].SendBang(thread);
    return;
  }
  if (fetchedLength == 0) {
    // A key holding nothing is still a hit — the miss outlet is what says
    // "no such key". Nothing leaves the data outlet, which is the .sprintf rule
    // that an object with nothing to say says nothing.
    return;
  }
  SendAtom(outputs[0], fetched, fetchedLength, turns, thread);
}

void gDict::HandleDelete(const std::string& text, std::size_t argOffset) {
  if (LeavesToSource(store)) return;
  std::size_t begin = 0;
  std::size_t length = 0;
  if (!ReadPath(text, argOffset, begin, length)) {
    Refuse();
    return;
  }

  Change({text.c_str() + begin, length, 0, dictStore::ERASE});
}

void gDict::HandleClear() {
  if (LeavesToSource(store)) return;
  Change({nullptr, 0, 0, dictStore::EMPTY});
}

void gDict::Change(const textMessage& change) {
  dropped.fetch_add(store.Change(change), std::memory_order_relaxed);
}

void gDict::HandleGetSize(YSE::THREAD thread) {
  std::size_t size = 0;
  {
    const dictStoreReader guard(store);
    if (!guard.Held()) {
      if (!turns.Again(*this)) Refuse();
      return;
    }
    size = store->count;
  }
  outputs[0].SendInt(static_cast<int>(size), thread);
}

void gDict::HandleGetKeys(YSE::THREAD thread) {
  keyScratch.Clear();
  {
    const dictStoreReader guard(store);
    if (!guard.Held()) {
      if (!turns.Again(*this)) Refuse();
      return;
    }
    for (std::size_t i = 0; i < store->count; i++) {
      const std::string& key = store->entries[i].key;
      const std::size_t separator = key.find(kDictPathSeparator);
      const std::size_t length = (separator == std::string::npos) ? key.size() : separator;

      // Top-level keys, each reported once: "voice::1::freq" and
      // "voice::2::freq" are two entries under one key, and a `getkeys` that
      // said "voice voice" would be reporting storage rather than structure.
      bool seen = false;
      for (std::size_t j = 0; j < keyScratch.Size() && !seen; j++) {
        seen = keyScratch.AtomLength(j) == length &&
               std::memcmp(keyScratch.AtomText(j), key.data(), length) == 0;
      }
      if (seen) continue;
      // Refused rather than truncated when the list outgrows the working
      // buffer, and counted for the reason every other refusal here is.
      if (!keyScratch.Add(key.data(), length)) Refuse();
    }
  }
  SendAtoms(outputs[0], keyScratch, turns, thread);
}

// ─── persistence ──────────────────────────────────────────────────────────────

bool gDict::DumpState(nlohmann::json::value_type& json) {
  // Control thread — patcherImplementation::DumpJSON holds mtx — but the guard
  // is still taken, because a message may be arriving from a rendering graph
  // while the patch is being saved. Through saveGuard, which waits that message
  // out rather than skipping the contents (issue #940).
  //
  // Every .dict bound to a shared dictionary writes the contents, not one
  // nominated owner: they are all reading one table, so the copies are
  // identical, and a single writer would mean the dictionary silently stopped
  // being saved the day that one object was deleted from the patch. Restoring
  // is where the duplication is resolved — see RestoreState.
  const dictStoreReader guard(store, storeSave());
  if (!guard.Held()) return false;
  if (store->count == 0) return true;

  nlohmann::json contents;
  DictToJson(*store, contents);
  json["contents"] = contents;

  // The patch file's objects are nlohmann::json objects, which sort their
  // members, so "contents" alone reloads alphabetically at every level. The
  // flat paths in storage order travel beside it and RestoreState stores in
  // that order (issue #1243). A patch without this list still loads, in the
  // order "contents" holds.
  nlohmann::json order = nlohmann::json::array();
  for (std::size_t i = 0; i < store->count; i++)
    order.push_back(store->entries[i].key);
  json["order"] = order;
  return true;
}

void gDict::RestoreState(const nlohmann::json::value_type& json) {
  // Only the first .dict to bind the dictionary fills it. Within one patch that
  // makes the first .dict of a name the one that loads and its siblings adopt
  // what it loaded; across patchers it means a patch opened into an engine where
  // its name is already live joins the running dictionary rather than resetting
  // it under whatever is already using it. `.coll`'s rule, for `.coll`'s reason.
  if (!createdStore) return;

  const auto stored = json.find("contents");
  if (stored == json.end() || !stored->is_object()) return;

  // The storage order the save recorded (issue #1243). Read before taking the
  // guard: building it allocates, and none of it touches the store.
  std::vector<std::string> order;
  const auto savedOrder = json.find("order");
  if (savedOrder != json.end() && savedOrder->is_array()) {
    order.reserve(savedOrder->size());
    for (const auto& path : *savedOrder) {
      if (path.is_string()) order.push_back(path.get<std::string>());
    }
  }

  const dictStoreGuard guard(store, storeWait());
  // A store some .dict.* binder created and filled before any .dict arrived is
  // live data, and the first .dict adopts it rather than rewinding it — the
  // same promise the creator rule made (issue #1250). A store loaded from this
  // parse is still empty here.
  if (store->count != 0) return;
  DictFromJson(*stored, *store, &order);
}

// ─── diagnostics ──────────────────────────────────────────────────────────────

std::string gDict::Lookup(const std::string& path) const {
  const dictStoreReader guard(store);
  if (!guard.Held()) return std::string();
  const std::size_t at = DictFind(*store, path.c_str(), path.size());
  if (at >= store->count) return std::string();
  return store->entries[at].value;
}

std::string gDict::KeyAt(std::size_t position) const {
  const dictStoreReader guard(store);
  if (!guard.Held()) return std::string();
  if (position >= store->count) return std::string();
  return store->entries[position].key;
}
