#ifndef NOTE_SERVICE_H_
#define NOTE_SERVICE_H_

// notas-voz: turns each saved transcript into a Markdown note on the SD card, in the style
// of forrest-notes. The configured LLM (OpenAI-compatible, see local_ai_service) cleans the
// transcript and returns title, summary, tasks, tags and an optional event; the note keeps
// the original transcript in a folded callout. If the LLM fails, the raw transcript is
// written as an "unprocessed" note that `notas` (USB console) can retry later.

#include <string>

#include "esp_err.h"

namespace note_service {

struct Status {
    int queued = 0;
    int written = 0;
    int unprocessed = 0;
    int failed = 0;
    std::string last_note_path;
    std::string last_error;
};

// Registers for "transcript saved" events from the recording archive.
esp_err_t Init();
// Queue one recording; the worker writes (or rewrites) its note.
bool Enqueue(const std::string& recording_id);
// Queue every transcribed recording whose note is missing or unprocessed (or all of them).
int EnqueuePending(bool all);
Status GetStatus();
// The worker is writing notes (LLM call or SD write in progress, or more queued).
bool IsBusy();

}  // namespace note_service

#endif  // NOTE_SERVICE_H_
