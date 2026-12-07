# Markdown notes

`components/note_service` turns every saved transcript into a Markdown note on the SD
card, in the spirit of [forrest-notes](https://github.com/Forrest404/forrest-notes).

## Flow

1. A recording is saved and transcribed; `recording_archive_service::SaveTranscript`
   writes `recordings/<id>.txt` (or `todos/<id>.txt`).
2. The archive calls the transcript-saved hook, and `note_service` queues the recording.
3. A short-lived worker (PSRAM stack) sends the LLM the recording date (local time and
   weekday), the tag chosen on the device (note, idea or task) and the transcript, and
   asks for a JSON note: title, one-line summary, clean text, tags, tasks and an optional
   event.
4. The Markdown is written to `<CONFIG_FOLLOWUP_NOTES_DIR>/AAAA-MM-DD HHMM Title.md`
   (default folder `notas`). File names keep accents (`CONFIG_FATFS_API_ENCODING_UTF_8`).

Re-transcribing a recording regenerates its note in place: the hidden index
`notas/.indice/<recording id>` stores the note's file name, so the old file is replaced
even if the title changed, the recording moved between `recordings/` and `todos/`, or it
was soft-deleted. Deleting a recording does not delete its note.

If the LLM fails, the note is written with the raw transcript and
`estado: sin-procesar`. `notas` on the USB console queues every transcribed recording
whose note is missing or unprocessed; `notas todas` regenerates them all.

## Format

```markdown
---
titulo: "Recado de electrónica"
fecha: 2026-12-07T16:02
tipo: nota-de-voz
categoria: tarea          # tag chosen on the device: nota, idea or tarea
duracion: 7 s
origen: folloup
estado: procesada         # or sin-procesar
modelo: "deeprelay/deepseek-v4.1-flash"
grabacion: rec_127_969180
tags: [nota-de-voz, tarea, compras, electronica]
evento_titulo: "Ir a la tienda de electrónica"   # only when a dated plan is mentioned
evento_inicio: 2026-12-08
evento_todo_el_dia: true
---

# Recado de electrónica

> [!summary] Resumen
> One sentence.

Clean text, without filler words.

## Tareas

- [ ] Comprar un par de condensadores de 100 microfaradios y estaño

> [!quote]- Transcripción original
> What was said, verbatim.
```

The prompt asks for Spanish (Spain), keeps every fact, never invents times (a date
without a time becomes an all-day event) and avoids em dashes; any em dash that slips
through is replaced with a comma. Adjust the prompt in `note_service.cpp` for another
language.
