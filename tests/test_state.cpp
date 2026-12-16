#include "core/editor_document.h"
#include "core/editor_save.h"
#include "recorder/audio_queue.h"
#include "recorder/recording_output.h"
#include "recorder/record_deadline.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

struct Bitmap {
    std::unique_ptr<int> value;
    Bitmap() = default;
    explicit Bitmap(int n) : value(std::make_unique<int>(n)) {}
    Bitmap(Bitmap&&) = default;
    Bitmap& operator=(Bitmap&&) = default;
};

void AudioBoundAndFailure() {
    pellic::AudioQueue queue(4, 2);
    const int16_t samples[8]{};
    CHECK(queue.Push(samples, 2, 100));
    CHECK(queue.Push(samples, 2, 200));
    CHECK(!queue.Push(samples, 1, 300));
    CHECK(queue.Frames() == 4);
    auto chunks = queue.Take();
    CHECK(queue.Frames() == 0 && chunks.size() == 2);
    int calls = 0;
    CHECK(!pellic::WriteAudioChunks(chunks, [&](const auto&) { return ++calls < 1; }));
    CHECK(calls == 1); // no later success may hide the first failed audio write
    CHECK(queue.Push(samples, 4, 400));
    CHECK(!queue.Push(nullptr, 1, 0));
}

void EditorHistoryAndSave() {
    pellic::EditorDocument<Bitmap, int> doc([](const Bitmap& b) { return b.value ? 4 : 0; }, 3, 16);
    doc.baseImage = Bitmap(100);
    doc.PushUndoAnnotations(); doc.annotations = {1, 2}; doc.MarkChanged();
    CHECK(doc.Dirty());
    CHECK(!pellic::SaveEditorSnapshot(doc, 5, [](int) { return false; }));
    CHECK(doc.Dirty());
    CHECK(pellic::SaveEditorSnapshot(doc, 5, [](int) { return true; }));
    CHECK(!doc.Dirty());
    CHECK(doc.Undo().applied && doc.annotations.empty() && doc.Dirty());
    CHECK(doc.Redo().applied && doc.annotations == std::vector<int>({1, 2}) && !doc.Dirty());
    Bitmap cropped(50);
    doc.PushUndoCrop(std::move(doc.baseImage)); doc.baseImage = std::move(cropped); doc.MarkChanged();
    CHECK(doc.Undo().bitmapChanged && *doc.baseImage.value == 100 && !doc.Dirty());
    CHECK(doc.Redo().bitmapChanged && *doc.baseImage.value == 50 && doc.Dirty());
    CHECK(pellic::SaveEditorSnapshot(doc, 5, [&](int) { doc.MarkChanged(); return true; }));
    CHECK(doc.Dirty()); // older saved snapshot cannot clear newer edits
    for (int i = 0; i < 8; ++i) { doc.PushUndoAnnotations(); doc.annotations.push_back(i); doc.MarkChanged(); }
    int undo = 0; while (doc.Undo().applied) ++undo;
    CHECK(undo == 3);
}

void RecordingPublication() {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / ("pellic-state-" + std::to_string(std::random_device{}()));
    fs::create_directory(dir);
    std::wstring error;
    const auto target = dir / "record.mp4";
    pellic::RecordingOutput output;
    CHECK(output.Begin(target, error));
    CHECK(!fs::exists(target));
    CHECK(!output.Publish(error)); // empty/missing output is never a completion
    { std::ofstream file(output.WorkingPath()); file << "complete"; }
    CHECK(output.Publish(error));
    CHECK(fs::exists(target) && !fs::exists(output.WorkingPath()));
    pellic::RecordingOutput collision;
    CHECK(collision.Begin(target, error));
    { std::ofstream file(collision.WorkingPath()); file << "replacement"; }
    CHECK(!collision.Publish(error));
    CHECK(fs::exists(collision.WorkingPath()));
    std::ifstream saved(target); std::string value; saved >> value; saved.close();
    CHECK(value == "complete");
    fs::path abandoned;
    { pellic::RecordingOutput crash; CHECK(crash.Begin(dir / "crashed.gif", error));
      abandoned = crash.WorkingPath(); std::ofstream file(abandoned); file << "partial"; }
    CHECK(fs::exists(abandoned) && !fs::exists(dir / "crashed.gif"));
    // A later session only publishes its own artifact and leaves old work intact.
    pellic::RecordingOutput next; CHECK(next.Begin(dir / "next.gif", error));
    { std::ofstream file(next.WorkingPath()); file << "valid"; }
    CHECK(next.Publish(error) && fs::exists(abandoned));
    fs::remove_all(dir);
}

void RecordingDeadlines() {
    using pellic::RecordDeadline;
    using pellic::RecordDeadlineStage;
    const pellic::RecordTimeouts limits{30, 15, 20};
    RecordDeadline startup(limits);
    CHECK(startup.Start(100));
    CHECK(!startup.Start(101));
    CHECK(!startup.Expired(129));
    CHECK(startup.Expired(130));
    CHECK(!startup.Running(130) && !startup.Complete(130));
    CHECK(!startup.Stop(131)); // cancellation cannot revive an already expired startup

    RecordDeadline steady(limits);
    CHECK(steady.Start(0) && steady.Running(10));
    for (uint64_t t = 11; t < 1000; ++t) CHECK(steady.Progress(t));
    CHECK(!steady.Expired(1013) && steady.Expired(1014));
    CHECK(!steady.Progress(1014) && !steady.Complete(1015));

    RecordDeadline stop(limits);
    CHECK(stop.Start(0) && stop.Running(1) && stop.Stop(5));
    CHECK(stop.Stage() == RecordDeadlineStage::Stopping);
    CHECK(stop.Progress(10)); // normal in-flight frame after a stop request
    CHECK(stop.Stop(20));
    CHECK(stop.Remaining(20) == 5); // progress/repeated stop never extends drain
    CHECK(!stop.Complete(25)); // reject a late successful join before any publication

    RecordDeadline complete(limits);
    CHECK(complete.Start(0) && complete.Running(1) && complete.Stop(2));
    CHECK(complete.Complete(21));
    CHECK(!complete.Expired(1000000)); // no limit while the UI waits for the user
    CHECK(complete.Start(1000000)); // a failed startup can be retried after clean completion
    CHECK(complete.Stop(1000025));
    CHECK(complete.Remaining(1000025) == 5); // cancellation keeps the startup cap

    RecordDeadline cancelled(limits);
    CHECK(cancelled.Stop(50)); // cancelled Ready must still bound discovery/destructors
    CHECK(!cancelled.Expired(69) && cancelled.Expired(70));
}

int main() {
    try { AudioBoundAndFailure(); EditorHistoryAndSave(); RecordingPublication(); RecordingDeadlines(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    std::cout << "audio bounds/failure, editor history/save, publication/interrupt/collision, recording deadlines passed\n";
    return 0;
}
