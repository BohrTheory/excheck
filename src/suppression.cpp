#include "suppression.hpp"

#include <string_view>

namespace xc {
namespace {
using std::string_view;
constexpr string_view directive = "excheck-suppress";

string_view trim(string_view value) {
    constexpr string_view spaces = " \t\r\f\v";
    auto first = value.find_first_not_of(spaces);
    if (first == value.npos) return {};
    return value.substr(first, value.find_last_not_of(spaces) - first + 1);
}
bool suppressesExternal(string_view comment) {
    if (!comment.starts_with("//")) return false;
    auto body = trim(comment.substr(2));
    auto split = body.find_first_of(" \t");
    return split != body.npos && body.substr(0, split) == directive && trim(body.substr(split)) == "EX007";
}

struct Position {
    CXFile file{};
    unsigned line{}, offset{};
    explicit Position(CXSourceLocation loc) {
        clang_getExpansionLocation(loc, &file, &line, nullptr, &offset);
    }
};
struct Tokens {
    CXTranslationUnit tu;
    CXToken* data{};
    unsigned count{};
    Tokens(CXTranslationUnit unit, CXFile file, unsigned size) : tu(unit) {
        auto range = clang_getRange(clang_getLocationForOffset(tu, file, 0), clang_getLocationForOffset(tu, file, size));
        clang_tokenize(tu, range, &data, &count);
    }
    ~Tokens() { clang_disposeTokens(tu, data, count); }
    Position start(unsigned i) const { return Position(clang_getTokenLocation(tu, data[i])); }
    bool punct(unsigned i, char ch, string_view contents) const {
        if (i >= count || clang_getTokenKind(data[i]) != CXToken_Punctuation) return false;
        auto offset = start(i).offset;
        return offset < contents.size() && contents[offset] == ch;
    }
    bool spells(unsigned i, string_view text, string_view contents) const {
        if (i >= count) return false;
        auto offset = start(i).offset;
        auto end = Position(clang_getRangeEnd(clang_getTokenExtent(tu, data[i]))).offset;
        return offset <= contents.size() && end >= offset && contents.substr(offset, end - offset) == text;
    }
};

void indexFile(CXTranslationUnit tu, CXFile file, std::unordered_set<unsigned>& starts) {
    size_t size{};
    auto data = clang_getFileContents(tu, file, &size);
    if (!data) return;
    string_view contents(data, size);
    // Most source files need no tokenization. In opted-in files libclang's
    // lexer distinguishes comments from examples embedded in raw strings.
    if (contents.find(directive) == contents.npos) return;
    Tokens tokens(tu, file, static_cast<unsigned>(size));
    for (unsigned i = 0; i + 1 < tokens.count; ++i) {
        if (clang_getTokenKind(tokens.data[i]) != CXToken_Comment) continue;
        auto mark = tokens.start(i);
        auto end = Position(clang_getRangeEnd(clang_getTokenExtent(tu, tokens.data[i])));
        if (mark.file != file || end.offset > size || end.offset < mark.offset ||
            !suppressesExternal(contents.substr(mark.offset, end.offset - mark.offset))) continue;
        auto newline = contents.substr(0, mark.offset).find_last_of("\r\n");
        size_t begin = newline == contents.npos ? 0 : newline + 1;
        if (begin == 0 && contents.starts_with("\xEF\xBB\xBF")) begin = 3;
        if (!trim(contents.substr(begin, mark.offset - begin)).empty()) continue;
        unsigned next = i + 1;
        if (tokens.start(next).line != mark.line + 1 || clang_getTokenKind(tokens.data[next]) == CXToken_Comment) continue;
        // A C++ [[attribute]] can appear outside a function cursor's extent.
        // The same applies to a single-declaration language linkage prefix.
        while (next < tokens.count) {
            starts.insert(tokens.start(next).offset);
            if (tokens.punct(next, '[', contents) && tokens.punct(next + 1, '[', contents)) {
                unsigned depth = 0;
                do {
                    if (tokens.punct(next, '[', contents)) ++depth;
                    else if (tokens.punct(next, ']', contents)) --depth;
                    ++next;
                } while (next < tokens.count && depth);
            } else if (tokens.spells(next, "extern", contents) &&
                       (tokens.spells(next + 1, "\"C\"", contents) || tokens.spells(next + 1, "\"C++\"", contents))) {
                next += 2;
            } else break;
            while (next < tokens.count && clang_getTokenKind(tokens.data[next]) == CXToken_Comment) ++next;
        }
    }
}
}

bool Suppressions::atDeclaration(CXCursor function) {
    auto start = Position(clang_getRangeStart(clang_getCursorExtent(function)));
    if (!start.file) return false;
    auto [it, first] = starts_.try_emplace(start.file);
    if (first) indexFile(clang_Cursor_getTranslationUnit(function), start.file, it->second);
    const auto& offsets = it->second;
    if (offsets.empty()) return false;
    if (offsets.contains(start.offset)) return true;
    // Clang can put leading macro attributes outside the declaration extent.
    struct Lookup { CXFile file; const std::unordered_set<unsigned>& offsets; bool found; };
    Lookup lookup{start.file, offsets, false};
    clang_visitChildren(function, [](CXCursor child, CXCursor, CXClientData data) {
        auto& search = *static_cast<Lookup*>(data);
        if (clang_isAttribute(child.kind)) {
            auto pos = Position(clang_getRangeStart(clang_getCursorExtent(child)));
            if (pos.file == search.file && search.offsets.contains(pos.offset)) {
                search.found = true;
                return CXChildVisit_Break;
            }
        }
        return CXChildVisit_Continue;
    }, &lookup);
    return lookup.found;
}

bool Suppressions::externalFor(CXCursor function) {
    if (atDeclaration(function)) return true;
    auto pattern = clang_getSpecializedCursorTemplate(function);
    return !clang_Cursor_isNull(pattern) && atDeclaration(pattern);
}
}
