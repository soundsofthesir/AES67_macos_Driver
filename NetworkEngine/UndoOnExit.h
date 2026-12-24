//
// UndoOnExit.h
// AES67 macOS Driver
//

#pragma once

#include <functional>
#include <utility>

namespace AES67 {

/// Calls a function on leaving scope, unless dismissed first.
class UndoOnExit {
public:
    explicit UndoOnExit(std::function<void()> undo) : undo_(std::move(undo)) {}
    ~UndoOnExit() { if (undo_) undo_(); }
    UndoOnExit(const UndoOnExit&) = delete;
    UndoOnExit& operator=(const UndoOnExit&) = delete;
    void dismiss() { undo_ = nullptr; }

private:
    std::function<void()> undo_;
};

} // namespace AES67
