#include "note_service.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#include "cJSON.h"
#include "esp_log.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "local_ai_service.h"
#include "recording_archive_service.h"
#include "sdkconfig.h"

namespace note_service {
namespace {

using recording_archive_service::RecordingEntry;
using recording_archive_service::RecordingTag;

constexpr const char* kTag = "NoteService";
// ESP-IDF stack sizes are in bytes. Same budget as the other HTTPS workers plus room for
// the note composition (the strings themselves live on the heap).
constexpr uint32_t kWorkerStackBytes = 10240;
constexpr int64_t kMinValidEpoch = 1704067200;  // 2024-01-01 UTC
constexpr const char* kDays[] = {"domingo", "lunes", "martes", "miércoles", "jueves", "viernes", "sábado"};

constexpr const char* kPrompt = R"(Eres el editor de unas notas de voz personales. Recibes la transcripción literal de una nota grabada en un aparato de bolsillo y la conviertes en una nota limpia para Obsidian.

Reglas:
- Escribe en español de España. No inventes nada ni quites datos: conserva nombres, cifras, fechas y matices.
- Quita muletillas, repeticiones y frases a medias. Redacta en prosa clara y breve; si la nota enumera cosas, usa una lista con guiones.
- No uses rayas (—): usa comas, dos puntos o paréntesis.
- La etiqueta (nota, idea o tarea) la ha elegido el usuario en el aparato; tenla en cuenta al redactar.
- "tareas": acciones concretas que se desprenden de la nota, en infinitivo y empezando con mayúscula. Lista vacía si no hay.
- "evento": solo si menciona un plan con fecha u hora; resuelve las fechas relativas ("mañana", "el viernes") a partir de la fecha de grabación. No inventes horas: si no se dice una hora concreta ("por la tarde" no lo es), pon solo la fecha (AAAA-MM-DD) y "todo_el_dia": true. Si no hay plan, null.
- "etiquetas": de 1 a 4 temas, en minúsculas, sin #, con guiones en vez de espacios.

Responde solo con un objeto JSON, sin texto alrededor:
{"titulo": "de 3 a 6 palabras, sin punto final", "resumen": "una frase", "texto": "la nota limpia, en Markdown sencillo y sin títulos", "etiquetas": [], "tareas": [], "evento": null}
Formato de "evento" cuando lo haya: {"titulo": "...", "inicio": "AAAA-MM-DDTHH:MM o AAAA-MM-DD", "fin": "igual que inicio, o null", "todo_el_dia": false})";

std::mutex s_mutex;
std::deque<std::string> s_queue;
bool s_worker_running = false;
Status s_status;

using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

std::string Trim(std::string value)
{
    const auto nonspace = [](unsigned char c) { return !std::isspace(c); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), nonspace));
    value.erase(std::find_if(value.rbegin(), value.rend(), nonspace).base(), value.end());
    return value;
}

std::string Field(cJSON* root, const char* name)
{
    const auto* item = cJSON_GetObjectItemCaseSensitive(root, name);
    return cJSON_IsString(item) && item->valuestring ? item->valuestring : "";
}

// The vault avoids the em dash (U+2014) in prose: turn it into a comma.
std::string WithoutDashes(std::string text)
{
    static const std::string kDash = "\xE2\x80\x94";
    size_t pos = 0;
    while ((pos = text.find(kDash)) != std::string::npos) {
        size_t start = pos;
        while (start > 0 && text[start - 1] == ' ') --start;
        size_t end = pos + kDash.size();
        while (end < text.size() && text[end] == ' ') ++end;
        text.replace(start, end - start, ", ");
    }
    return text;
}

std::string Clean(const std::string& text) { return Trim(WithoutDashes(text)); }

std::string YamlString(const std::string& value)
{
    std::string out = "\"";
    for (const char c : value) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += ' ';
        } else if (static_cast<unsigned char>(c) >= 0x20) {
            out += c;
        }
    }
    return out + "\"";
}

// Obsidian tag: lowercase ASCII letters, digits, '-', '_', '/', and any UTF-8 letter bytes.
std::string TagText(const std::string& raw)
{
    std::string out;
    for (const unsigned char c : Trim(raw)) {
        if (c == '#') continue;
        if (std::isspace(c)) {
            if (!out.empty() && out.back() != '-') out += '-';
        } else if (c >= 0x80) {
            out += static_cast<char>(c);
        } else if (std::isalnum(c) || c == '-' || c == '_' || c == '/') {
            out += static_cast<char>(std::tolower(c));
        }
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out;
}

// Safe for FAT and Obsidian; at most ~80 bytes, never cut inside a UTF-8 sequence.
std::string FileTitle(const std::string& title)
{
    std::string out;
    for (const unsigned char c : title) {
        if (c < 0x20 || std::strchr("\\/:*?\"<>|#^[]", c) != nullptr) continue;
        if (c == ' ' && (out.empty() || out.back() == ' ')) continue;
        out += static_cast<char>(c);
    }
    if (out.size() > 80) {
        size_t cut = 80;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out.resize(cut);
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    return out.empty() ? "Nota de voz" : out;
}

std::string Capitalized(std::string text)
{
    if (!text.empty() && static_cast<unsigned char>(text[0]) < 0x80) {
        text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
    }
    return text;
}

bool IsDateTime(const std::string& value)
{
    return !value.empty() && value.size() <= 16 &&
        std::all_of(value.begin(), value.end(), [](unsigned char c) {
            return std::isdigit(c) || c == '-' || c == ':' || c == 'T';
        });
}

const char* CategoryWord(RecordingTag tag)
{
    switch (tag) {
        case RecordingTag::kTask: return "tarea";
        case RecordingTag::kIdea: return "idea";
        default: return "nota";
    }
}

struct LocalTime {
    bool valid = false;
    struct tm tm = {};
};

LocalTime ToLocal(const RecordingEntry& entry)
{
    LocalTime local;
    if (!entry.metadata.time_valid || entry.metadata.created_unix_seconds < kMinValidEpoch) {
        return local;
    }
    const time_t seconds = static_cast<time_t>(entry.metadata.created_unix_seconds);
    local.valid = localtime_r(&seconds, &local.tm) != nullptr;
    return local;
}

std::string Format(const struct tm& tm, const char* pattern)
{
    char buffer[48] = {};
    std::strftime(buffer, sizeof(buffer), pattern, &tm);
    return buffer;
}

struct ParsedNote {
    bool ok = false;
    std::string title;
    std::string summary;
    std::string body;
    std::vector<std::string> tags;
    std::vector<std::string> tasks;
    bool has_event = false;
    std::string event_title;
    std::string event_start;
    std::string event_end;
    bool event_all_day = false;
};

std::vector<std::string> Strings(cJSON* root, const char* name)
{
    std::vector<std::string> values;
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(root, name)) {
        if (cJSON_IsString(item) && item->valuestring) {
            std::string value = Clean(item->valuestring);
            if (!value.empty()) values.push_back(std::move(value));
        }
    }
    return values;
}

ParsedNote Parse(const std::string& text)
{
    ParsedNote note;
    const size_t start = text.find('{');
    const size_t end = text.rfind('}');
    if (start == std::string::npos || end == std::string::npos || end < start) return note;
    Json root(cJSON_ParseWithLength(text.data() + start, end - start + 1), cJSON_Delete);
    if (!cJSON_IsObject(root.get())) return note;
    note.title = Clean(Field(root.get(), "titulo"));
    while (!note.title.empty() && note.title.back() == '.') note.title.pop_back();
    note.summary = Clean(Field(root.get(), "resumen"));
    note.body = Clean(Field(root.get(), "texto"));
    note.tags = Strings(root.get(), "etiquetas");
    note.tasks = Strings(root.get(), "tareas");
    cJSON* event = cJSON_GetObjectItemCaseSensitive(root.get(), "evento");
    if (cJSON_IsObject(event)) {
        note.event_start = Field(event, "inicio");
        note.event_end = Field(event, "fin");
        note.event_title = Clean(Field(event, "titulo"));
        note.event_all_day = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(event, "todo_el_dia"));
        note.has_event = IsDateTime(note.event_start);
        if (!IsDateTime(note.event_end)) note.event_end.clear();
    }
    note.ok = !note.title.empty() && !note.body.empty();
    return note;
}

std::string Quoted(const std::string& text)
{
    std::string out;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t end = text.find('\n', start);
        const std::string line = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
        out += line.empty() ? ">\n" : "> " + line + "\n";
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return out;
}

std::string RawTitle(const std::string& transcript)
{
    std::string title;
    int words = 0;
    size_t pos = 0;
    while (pos < transcript.size() && words < 6) {
        while (pos < transcript.size() && std::isspace(static_cast<unsigned char>(transcript[pos]))) ++pos;
        const size_t end = transcript.find_first_of(" \t\r\n", pos);
        const std::string word = transcript.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        if (!word.empty()) {
            title += (title.empty() ? "" : " ") + word;
            ++words;
        }
        if (end == std::string::npos) break;
        pos = end;
    }
    while (!title.empty() && std::strchr(".,;:", title.back()) != nullptr) title.pop_back();
    return title.empty() ? "Nota de voz" : title;
}

std::string Compose(const RecordingEntry& entry, const std::string& transcript, const ParsedNote& note,
                    const LocalTime& local, const std::string& model, std::string* title_out)
{
    const std::string category = CategoryWord(entry.metadata.tag);
    const std::string title = note.ok ? note.title : RawTitle(transcript);
    *title_out = title;

    std::vector<std::string> tags = {"nota-de-voz", category};
    if (note.ok) {
        for (const auto& raw : note.tags) {
            const std::string tag = TagText(raw);
            if (!tag.empty() && std::find(tags.begin(), tags.end(), tag) == tags.end()) tags.push_back(tag);
        }
    }
    std::string tag_list;
    for (const auto& tag : tags) tag_list += (tag_list.empty() ? "" : ", ") + tag;

    std::string md = "---\n";
    md += "titulo: " + YamlString(title) + "\n";
    if (local.valid) md += "fecha: " + Format(local.tm, "%Y-%m-%dT%H:%M") + "\n";
    md += "tipo: nota-de-voz\n";
    md += "categoria: " + category + "\n";
    md += "duracion: " + std::to_string((entry.metadata.duration_ms + 500) / 1000) + " s\n";
    md += "origen: folloup\n";
    md += std::string("estado: ") + (note.ok ? "procesada" : "sin-procesar") + "\n";
    if (note.ok && !model.empty()) md += "modelo: " + YamlString(model) + "\n";
    md += "grabacion: " + entry.recording_id + "\n";
    md += "tags: [" + tag_list + "]\n";
    if (note.ok && note.has_event) {
        md += "evento_titulo: " + YamlString(note.event_title.empty() ? title : note.event_title) + "\n";
        md += "evento_inicio: " + note.event_start + "\n";
        if (!note.event_end.empty()) md += "evento_fin: " + note.event_end + "\n";
        md += std::string("evento_todo_el_dia: ") + (note.event_all_day ? "true" : "false") + "\n";
    }
    md += "---\n\n# " + title + "\n\n";

    if (note.ok) {
        if (!note.summary.empty()) md += "> [!summary] Resumen\n> " + note.summary + "\n\n";
        md += note.body + "\n\n";
        if (!note.tasks.empty()) {
            md += "## Tareas\n\n";
            for (const auto& task : note.tasks) md += "- [ ] " + Capitalized(task) + "\n";
            md += "\n";
        }
        md += "> [!quote]- Transcripción original\n" + Quoted(transcript);
    } else {
        md += "> [!warning] Sin procesar\n"
              "> No se pudo ordenar con el LLM; esta es la transcripción tal cual. "
              "Para reintentarlo, `notas` en la consola USB.\n\n";
        md += "> [!quote] Transcripción\n" + Quoted(transcript);
    }
    return md;
}

void Process(const std::string& recording_id)
{
    RecordingEntry entry;
    if (!recording_archive_service::GetRecording(recording_id, &entry)) {
        ESP_LOGW(kTag, "Recording not found: %s", recording_id.c_str());
        std::lock_guard<std::mutex> lock(s_mutex);
        ++s_status.failed;
        s_status.last_error = "Recording not found";
        return;
    }
    const std::string transcript = Trim(entry.transcript_text);
    if (transcript.empty()) {
        ESP_LOGI(kTag, "No transcript yet for %s; skipping", recording_id.c_str());
        return;
    }

    const LocalTime local = ToLocal(entry);
    std::string request = "Fecha de grabación: ";
    request += local.valid ? std::string(kDays[local.tm.tm_wday]) + " " + Format(local.tm, "%Y-%m-%d %H:%M")
                           : std::string("desconocida");
    request += "\nEtiqueta elegida en el aparato: ";
    request += CategoryWord(entry.metadata.tag);
    request += "\n\nTranscripción:\n" + transcript;

    const local_ai_service::TextResult result = local_ai_service::Chat(kPrompt, request, 1500, 0.2f);
    ParsedNote note;
    std::string error;
    if (result.success) {
        note = Parse(result.text);
        if (!note.ok) error = "LLM did not return a valid JSON note";
    } else {
        error = result.error_message.empty() ? result.error_code : result.error_message;
    }
    if (!error.empty()) ESP_LOGW(kTag, "Note for %s stays unprocessed: %s", recording_id.c_str(), error.c_str());

    std::string title;
    const std::string model = local_ai_service::GetSnapshot().settings.llm_model;
    const std::string markdown = Compose(entry, transcript, note, local, model, &title);
    const std::string file_name =
        (local.valid ? Format(local.tm, "%Y-%m-%d %H%M") : std::string("sin-fecha")) + " " + FileTitle(title) + ".md";
    const recording_archive_service::SaveResult saved =
        recording_archive_service::SaveNote(recording_id, file_name, markdown);

    std::lock_guard<std::mutex> lock(s_mutex);
    if (!saved.success) {
        ++s_status.failed;
        s_status.last_error = saved.error_message.empty() ? saved.error_code : saved.error_message;
        ESP_LOGW(kTag, "Could not save note for %s: %s", recording_id.c_str(), s_status.last_error.c_str());
        return;
    }
    ++(note.ok ? s_status.written : s_status.unprocessed);
    s_status.last_note_path = saved.note_path;
    if (!error.empty()) s_status.last_error = error;
}

void WorkerTask(void*)
{
    while (true) {
        std::string recording_id;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            if (s_queue.empty()) {
                s_worker_running = false;
                s_status.queued = 0;
                break;
            }
            recording_id = s_queue.front();
            s_queue.pop_front();
            s_status.queued = static_cast<int>(s_queue.size());
        }
        Process(recording_id);
    }
    vTaskDeleteWithCaps(nullptr);
}

bool StartWorkerLocked()
{
    if (s_worker_running) return true;
    s_worker_running = true;
    // PSRAM stack: internal RAM is too tight once Wi-Fi is up. The worker only does HTTPS and SD.
    if (xTaskCreatePinnedToCoreWithCaps(WorkerTask, "notes", kWorkerStackBytes, nullptr,
                                        followup_task_config::kPriorityLocalAi, nullptr,
                                        followup_task_config::kSystemCore,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_worker_running = false;
        ESP_LOGW(kTag, "Could not start the notes worker");
        return false;
    }
    return true;
}

void OnTranscriptSaved(const std::string& recording_id, void*)
{
#if CONFIG_FOLLOWUP_NOTES_ENABLED
    (void)Enqueue(recording_id);
#else
    (void)recording_id;
#endif
}

}  // namespace

esp_err_t Init()
{
    recording_archive_service::SetTranscriptSavedHandler(OnTranscriptSaved, nullptr);
    ESP_LOGI(kTag, "Markdown notes %s (folder /%s)",
             CONFIG_FOLLOWUP_NOTES_ENABLED ? "enabled" : "disabled", CONFIG_FOLLOWUP_NOTES_DIR);
    return ESP_OK;
}

bool Enqueue(const std::string& recording_id)
{
    if (recording_id.empty()) return false;
    std::lock_guard<std::mutex> lock(s_mutex);
    if (std::find(s_queue.begin(), s_queue.end(), recording_id) == s_queue.end()) {
        s_queue.push_back(recording_id);
    }
    s_status.queued = static_cast<int>(s_queue.size());
    return StartWorkerLocked();
}

int EnqueuePending(bool all)
{
    int count = 0;
    for (const RecordingEntry& entry : recording_archive_service::ListRecordings()) {
        if (!entry.metadata.has_transcript || Trim(entry.transcript_text).empty()) continue;
        const auto status = recording_archive_service::GetNoteStatus(entry.recording_id);
        if (status == recording_archive_service::NoteStatus::kUnknown) continue;
        if (all || status != recording_archive_service::NoteStatus::kProcessed) {
            if (Enqueue(entry.recording_id)) ++count;
        }
    }
    return count;
}

Status GetStatus()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_status;
}

bool IsBusy()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_worker_running;
}

}  // namespace note_service
