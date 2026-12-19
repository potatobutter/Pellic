#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace pellic {

// Editing state has no HWND, input messages, GDI+ scope, or file-system calls.
// Bitmap ownership is move-only; annotation-only history never copies pixels.
template<class Bitmap, class Annotation>
class EditorDocument {
public:
    struct HistoryChange { bool applied = false; bool bitmapChanged = false; };
    explicit EditorDocument(std::function<size_t(const Bitmap&)> bytes,
                            size_t maxSteps = 25, size_t maxBytes = 128 * 1024 * 1024)
        : bytes_(std::move(bytes)), maxSteps_(maxSteps), maxBytes_(maxBytes) {}
    Bitmap baseImage;
    std::vector<Annotation> annotations;
    std::wstring currentPath;

    bool Dirty() const noexcept { return revision_ != savedRevision_; }
    uint64_t Revision() const noexcept { return revision_; }
    void MarkChanged() noexcept { revision_ = ++sequence_; }
    void MarkSaved() noexcept { savedRevision_ = revision_; }
    void MarkSaved(uint64_t snapshotRevision) noexcept { savedRevision_ = snapshotRevision; }
    bool CanUndo() const noexcept { return !undo_.empty(); }
    bool CanRedo() const noexcept { return !redo_.empty(); }
    void PushUndoAnnotations() {
        Entry entry;
        entry.annotations = annotations;
        entry.revision = revision_;
        undo_.push_back(std::move(entry));
        redo_.clear();
        Trim();
    }
    void PushUndoCrop(Bitmap previousBase) {
        Entry entry;
        entry.hasBitmap = true;
        entry.bitmap = std::move(previousBase);
        entry.annotations = annotations;
        entry.revision = revision_;
        undo_.push_back(std::move(entry));
        redo_.clear();
        Trim();
    }
    HistoryChange Undo() { return Apply(undo_, redo_); }
    HistoryChange Redo() { return Apply(redo_, undo_); }
    void Clear() {
        baseImage = Bitmap{};
        annotations.clear();
        currentPath.clear();
        undo_.clear();
        redo_.clear();
        revision_ = savedRevision_ = sequence_ = 0;
    }
private:
    struct Entry {
        bool hasBitmap = false;
        Bitmap bitmap;
        std::vector<Annotation> annotations;
        uint64_t revision = 0;
    };
    std::deque<Entry> undo_, redo_;
    std::function<size_t(const Bitmap&)> bytes_;
    size_t maxSteps_, maxBytes_;
    uint64_t revision_ = 0, savedRevision_ = 0, sequence_ = 0;
    HistoryChange Apply(std::deque<Entry>& from, std::deque<Entry>& to) {
        if (from.empty()) return {};
        Entry previous = std::move(from.back());
        from.pop_back();
        Entry current;
        current.annotations = std::move(annotations);
        current.revision = revision_;
        if (previous.hasBitmap) {
            current.hasBitmap = true;
            current.bitmap = std::move(baseImage);
            baseImage = std::move(previous.bitmap);
        }
        annotations = std::move(previous.annotations);
        revision_ = previous.revision;
        to.push_back(std::move(current));
        Trim();
        return {true, previous.hasBitmap};
    }
    void Trim() {
        while (undo_.size() > maxSteps_) undo_.pop_front();
        while (redo_.size() > maxSteps_) redo_.pop_front();
        auto total = [&] {
            size_t result = 0;
            for (const auto& entry : undo_) result += bytes_(entry.bitmap);
            for (const auto& entry : redo_) result += bytes_(entry.bitmap);
            return result;
        };
        while (total() > maxBytes_) {
            if (!redo_.empty()) redo_.pop_front();
            else if (undo_.size() > 1) undo_.pop_front();
            else break;
        }
    }
};
}  // namespace pellic
