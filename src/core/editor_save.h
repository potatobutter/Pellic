#pragma once

#include <utility>

namespace pellic {
// The renderer supplies an owned immutable snapshot. The adapter must atomically
// commit its bytes (ImageBuffer::SaveAs already does temp + replace). A failed
// write never advances the saved revision, nor does an older in-flight snapshot
// clear edits made after it was captured.
template<class Document, class Snapshot, class Save>
bool SaveEditorSnapshot(Document& document, const Snapshot& snapshot, Save&& save) {
    const auto revision = document.Revision();
    if (!std::forward<Save>(save)(snapshot)) return false;
    document.MarkSaved(revision);
    return true;
}
}  // namespace pellic
