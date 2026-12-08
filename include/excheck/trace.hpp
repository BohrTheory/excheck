#pragma once

#include <compare>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>

namespace xc {
struct Location {
    std::string file;
    unsigned line{}, column{};
    auto operator<=>(const Location&) const = default;
};
struct Note {
    Location at;
    std::string text;
    auto operator<=>(const Note&) const = default;
};

// Prepending a call site retains one new note. All callers and diagnostics can
// share the remainder of an arbitrarily long exception path.
class Trace {
    struct Node {
        Note note;
        std::shared_ptr<Node> next;
        std::size_t length;

        Node(Note n, std::shared_ptr<Node> tail)
            : note(std::move(n)), next(std::move(tail)), length(next ? next->length + 1 : 1) {}
        ~Node() {
            // Destroy the uniquely owned suffix iteratively; a deep call graph
            // must not exhaust the stack when the last diagnostic goes away.
            while (next && next.use_count() == 1) {
                auto child = std::move(next);
                next = std::move(child->next);
            }
        }
    };
    std::shared_ptr<Node> head_;

public:
    class Iterator {
        const Node* node_;
    public:
        explicit Iterator(const Node* n) : node_(n) {}
        const Note& operator*() const { return node_->note; }
        Iterator& operator++() { node_ = node_->next.get(); return *this; }
        bool operator==(const Iterator&) const = default;
    };

    Trace() = default;
    Trace(std::initializer_list<Note> notes) {
        for (auto it = notes.end(); it != notes.begin();)
            head_ = std::make_shared<Node>(*--it, std::move(head_));
    }
    void prepend(Note note) { head_ = std::make_shared<Node>(std::move(note), head_); }
    std::size_t size() const { return head_ ? head_->length : 0; }
    Iterator begin() const { return Iterator(head_.get()); }
    Iterator end() const { return Iterator(nullptr); }

    std::strong_ordering operator<=>(const Trace& other) const {
        auto a = head_.get(), b = other.head_.get();
        while (a != b) {
            if (!a) return std::strong_ordering::less;
            if (!b) return std::strong_ordering::greater;
            if (auto cmp = a->note <=> b->note; cmp != 0) return cmp;
            a = a->next.get();
            b = b->next.get();
        }
        return std::strong_ordering::equal;
    }
    bool operator==(const Trace& other) const { return size() == other.size() && (*this <=> other) == 0; }
};
}
