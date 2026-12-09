#include "lock_image_runtime.h"

#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "storage_service.h"

namespace lock_image_runtime {
namespace {

constexpr const char* kTag = "LockImage";
constexpr int kMaxSourceSide = 4096;
constexpr int64_t kMaxSourcePixels = 4LL * 1000 * 1000;
constexpr size_t kReadChunkBytes = 32 * 1024;
// Bytes, in PSRAM: the caller is usually the input dispatcher, whose 4 KB stack is too
// small for FatFs plus the decoder. The worker only reads the SD card, never flash.
constexpr uint32_t kWorkerStackBytes = 8192;

template <typename T>
class PsramArray {
public:
    explicit PsramArray(size_t count)
        : data_(static_cast<T*>(
              heap_caps_malloc(count * sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)))
    {
    }
    ~PsramArray() { heap_caps_free(data_); }
    PsramArray(const PsramArray&) = delete;
    PsramArray& operator=(const PsramArray&) = delete;

    T* get() const { return data_; }
    explicit operator bool() const { return data_ != nullptr; }
    T& operator[](size_t index) const { return data_[index]; }

private:
    T* data_;
};

struct FileCloser {
    void operator()(FILE* file) const
    {
        if (file != nullptr) {
            fclose(file);
        }
    }
};
using FilePtr = std::unique_ptr<FILE, FileCloser>;

struct Channel {
    uint32_t mask = 0;
    int shift = 0;
    uint32_t max = 0;
};

struct BmpInfo {
    int width = 0;
    int height = 0;
    bool top_down = false;
    int bpp = 0;
    uint32_t pixel_offset = 0;
    uint32_t row_bytes = 0;
    Channel red;
    Channel green;
    Channel blue;
    uint8_t palette_gray[256] = {};
};

struct Job {
    SemaphoreHandle_t done = nullptr;
    bool ready = false;
};

std::mutex s_mutex;
uint8_t* s_bits = nullptr;
bool s_bits_valid = false;
std::string s_loaded_key;
std::string s_last_path;

uint16_t ReadU16(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t ReadU32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint8_t Luma(uint32_t red, uint32_t green, uint32_t blue)
{
    return static_cast<uint8_t>((red * 77 + green * 150 + blue * 29) >> 8);
}

Channel MakeChannel(uint32_t mask)
{
    Channel channel;
    channel.mask = mask;
    if (mask == 0) {
        return channel;
    }
    while (((mask >> channel.shift) & 1U) == 0) {
        ++channel.shift;
    }
    channel.max = mask >> channel.shift;
    return channel;
}

uint32_t ChannelValue(const Channel& channel, uint32_t pixel)
{
    if (channel.max == 0) {
        return 0;
    }
    return ((pixel & channel.mask) >> channel.shift) * 255U / channel.max;
}

bool HasBmpExtension(const char* name)
{
    const size_t length = std::strlen(name);
    return length > 4 && strcasecmp(name + length - 4, ".bmp") == 0;
}

void ListBmps(const std::string& dir, std::vector<std::string>* out)
{
    DIR* handle = opendir(dir.c_str());
    if (handle == nullptr) {
        return;
    }
    while (const dirent* entry = readdir(handle)) {
        // Skips hidden files too, which covers the "._name" files macOS leaves on FAT cards.
        if (entry->d_name[0] == '.' || entry->d_type == DT_DIR || !HasBmpExtension(entry->d_name)) {
            continue;
        }
        out->push_back(dir + "/" + entry->d_name);
    }
    closedir(handle);
    std::sort(out->begin(), out->end());
}

std::vector<std::string> FindCandidates(const char* mount_point)
{
    const std::string root(mount_point);
    std::vector<std::string> candidates;
    ListBmps(root + "/bloqueo", &candidates);
    if (!candidates.empty()) {
        return candidates;
    }

    struct stat file_stat = {};
    const std::string crosspoint_single = root + "/sleep.bmp";
    if (stat(crosspoint_single.c_str(), &file_stat) == 0 && S_ISREG(file_stat.st_mode)) {
        candidates.push_back(crosspoint_single);
        return candidates;
    }

    ListBmps(root + "/.sleep", &candidates);
    if (!candidates.empty()) {
        return candidates;
    }
    ListBmps(root + "/sleep", &candidates);
    return candidates;
}

esp_err_t DecodeBmp(const std::string& path, uint8_t* bits);

size_t PickStartIndex(const std::vector<std::string>& candidates)
{
    if (candidates.size() == 1) {
        return 0;
    }
    size_t index = esp_random() % candidates.size();
    if (candidates[index] == s_last_path) {
        // Any other picture, so two locks in a row never show the same one.
        index = (index + 1 + esp_random() % (candidates.size() - 1)) % candidates.size();
    }
    return index;
}

bool TryPicture(const std::string& path)
{
    struct stat file_stat = {};
    if (stat(path.c_str(), &file_stat) != 0) {
        return false;
    }
    const std::string key = path + "|" + std::to_string(static_cast<long long>(file_stat.st_size)) +
                            "|" + std::to_string(static_cast<long long>(file_stat.st_mtime));
    if (s_bits_valid && key == s_loaded_key) {
        return true;
    }

    s_bits_valid = false;
    const int64_t started_us = esp_timer_get_time();
    const esp_err_t err = DecodeBmp(path, s_bits);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Lock picture %s unusable: %s", path.c_str(), esp_err_to_name(err));
        return false;
    }
    s_bits_valid = true;
    s_loaded_key = key;
    ESP_LOGI(kTag, "Lock picture ready in %lld ms",
             static_cast<long long>((esp_timer_get_time() - started_us) / 1000));
    return true;
}

esp_err_t ReadHeader(FILE* file, BmpInfo* info)
{
    uint8_t header[66] = {};
    const size_t got = fread(header, 1, sizeof(header), file);
    if (got < 54 || header[0] != 'B' || header[1] != 'M') {
        ESP_LOGW(kTag, "Not a BMP file");
        return ESP_ERR_INVALID_ARG;
    }

    const uint32_t dib_size = ReadU32(header + 14);
    const int32_t raw_width = static_cast<int32_t>(ReadU32(header + 18));
    const int32_t raw_height = static_cast<int32_t>(ReadU32(header + 22));
    const uint16_t planes = ReadU16(header + 26);
    const uint32_t compression = ReadU32(header + 30);
    const uint32_t colors_used = ReadU32(header + 46);
    info->pixel_offset = ReadU32(header + 10);
    info->bpp = ReadU16(header + 28);

    if (dib_size < 40 || planes != 1) {
        ESP_LOGW(kTag, "Unsupported BMP header (size %u, planes %u)",
                 static_cast<unsigned>(dib_size), static_cast<unsigned>(planes));
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (raw_width <= 0 || raw_height == 0 || raw_height == INT32_MIN || raw_width > kMaxSourceSide ||
        std::abs(raw_height) > kMaxSourceSide ||
        static_cast<int64_t>(raw_width) * std::abs(raw_height) > kMaxSourcePixels) {
        ESP_LOGW(kTag, "Unsupported BMP size %ldx%ld", static_cast<long>(raw_width),
                 static_cast<long>(raw_height));
        return ESP_ERR_NOT_SUPPORTED;
    }
    info->width = raw_width;
    info->height = std::abs(raw_height);
    info->top_down = raw_height < 0;

    const int bpp = info->bpp;
    const bool bitfields = compression == 3 || compression == 6;
    if (compression != 0 && !(bitfields && (bpp == 16 || bpp == 32))) {
        ESP_LOGW(kTag, "Unsupported BMP compression %u at %d bpp (save it uncompressed)",
                 static_cast<unsigned>(compression), bpp);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (bpp != 1 && bpp != 2 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) {
        ESP_LOGW(kTag, "Unsupported BMP depth %d bpp", bpp);
        return ESP_ERR_NOT_SUPPORTED;
    }
    info->row_bytes = ((static_cast<uint32_t>(info->width) * bpp + 31U) / 32U) * 4U;

    if (bitfields) {
        // BITMAPINFOHEADER keeps the masks right after the header and V4/V5 keep them
        // inside it; both put them at file offset 54.
        if (got < 66) {
            return ESP_ERR_INVALID_SIZE;
        }
        info->red = MakeChannel(ReadU32(header + 54));
        info->green = MakeChannel(ReadU32(header + 58));
        info->blue = MakeChannel(ReadU32(header + 62));
    } else if (bpp == 16) {
        info->red = MakeChannel(0x7C00);
        info->green = MakeChannel(0x03E0);
        info->blue = MakeChannel(0x001F);
    } else if (bpp == 32) {
        info->red = MakeChannel(0x00FF0000);
        info->green = MakeChannel(0x0000FF00);
        info->blue = MakeChannel(0x000000FF);
    }

    if (bpp <= 8) {
        const uint32_t max_colors = 1U << bpp;
        const uint32_t count = colors_used == 0 ? max_colors : std::min(colors_used, max_colors);
        uint8_t palette[256 * 4] = {};
        if (fseek(file, static_cast<long>(14 + dib_size), SEEK_SET) != 0 ||
            fread(palette, 4, count, file) != count) {
            ESP_LOGW(kTag, "BMP palette is truncated");
            return ESP_ERR_INVALID_SIZE;
        }
        for (uint32_t i = 0; i < count; ++i) {
            info->palette_gray[i] = Luma(palette[i * 4 + 2], palette[i * 4 + 1], palette[i * 4]);
        }
    }
    return ESP_OK;
}

void ConvertRow(const BmpInfo& info, const uint8_t* row, uint8_t* gray)
{
    const int width = info.width;
    switch (info.bpp) {
        case 1:
            for (int x = 0; x < width; ++x) {
                gray[x] = info.palette_gray[(row[x >> 3] >> (7 - (x & 7))) & 0x01];
            }
            break;
        case 2:
            for (int x = 0; x < width; ++x) {
                gray[x] = info.palette_gray[(row[x >> 2] >> (6 - 2 * (x & 3))) & 0x03];
            }
            break;
        case 4:
            for (int x = 0; x < width; ++x) {
                gray[x] = info.palette_gray[(row[x >> 1] >> ((x & 1) ? 0 : 4)) & 0x0F];
            }
            break;
        case 8:
            for (int x = 0; x < width; ++x) {
                gray[x] = info.palette_gray[row[x]];
            }
            break;
        case 16:
            for (int x = 0; x < width; ++x) {
                const uint32_t pixel = ReadU16(row + 2 * x);
                gray[x] = Luma(ChannelValue(info.red, pixel), ChannelValue(info.green, pixel),
                               ChannelValue(info.blue, pixel));
            }
            break;
        case 24:
            for (int x = 0; x < width; ++x) {
                const uint8_t* pixel = row + 3 * x;
                gray[x] = Luma(pixel[2], pixel[1], pixel[0]);
            }
            break;
        case 32:
        default:
            for (int x = 0; x < width; ++x) {
                const uint32_t pixel = ReadU32(row + 4 * x);
                gray[x] = Luma(ChannelValue(info.red, pixel), ChannelValue(info.green, pixel),
                               ChannelValue(info.blue, pixel));
            }
            break;
    }
}

// Reads the whole picture as 8-bit grey, top row first.
esp_err_t ReadPixels(FILE* file, const BmpInfo& info, uint8_t* gray)
{
    if (fseek(file, static_cast<long>(info.pixel_offset), SEEK_SET) != 0) {
        return ESP_ERR_INVALID_SIZE;
    }
    const uint32_t rows_per_chunk =
        std::max<uint32_t>(1, static_cast<uint32_t>(kReadChunkBytes / info.row_bytes));
    PsramArray<uint8_t> chunk(static_cast<size_t>(rows_per_chunk) * info.row_bytes);
    if (!chunk) {
        return ESP_ERR_NO_MEM;
    }

    int file_row = 0;
    while (file_row < info.height) {
        const uint32_t rows =
            std::min<uint32_t>(rows_per_chunk, static_cast<uint32_t>(info.height - file_row));
        if (fread(chunk.get(), info.row_bytes, rows, file) != rows) {
            ESP_LOGW(kTag, "BMP pixel data is truncated");
            return ESP_ERR_INVALID_SIZE;
        }
        for (uint32_t i = 0; i < rows; ++i, ++file_row) {
            const int y = info.top_down ? file_row : info.height - 1 - file_row;
            ConvertRow(info, chunk.get() + static_cast<size_t>(i) * info.row_bytes,
                       gray + static_cast<size_t>(y) * info.width);
        }
    }
    return ESP_OK;
}

// Scales the picture to fit the screen (turning a landscape one to portrait), then
// dithers it to 1 bit with serpentine Floyd-Steinberg.
esp_err_t RenderToBits(const BmpInfo& info, const uint8_t* source, uint8_t* bits)
{
    const int width = info.width;
    const int height = info.height;
    const bool rotate = width > height;
    const int fit_width = rotate ? height : width;
    const int fit_height = rotate ? width : height;
    // Clockwise turn: column x of the turned picture is source row (height - 1 - x).
    auto sample = [&](int x, int y) -> uint32_t {
        return rotate ? source[static_cast<size_t>(height - 1 - x) * width + y]
                      : source[static_cast<size_t>(y) * width + x];
    };

    int draw_width = kWidth;
    int draw_height = kHeight;
    if (static_cast<int64_t>(kWidth) * fit_height <= static_cast<int64_t>(kHeight) * fit_width) {
        draw_height = std::max(1, static_cast<int>(static_cast<int64_t>(fit_height) * kWidth / fit_width));
    } else {
        draw_width = std::max(1, static_cast<int>(static_cast<int64_t>(fit_width) * kHeight / fit_height));
    }
    const int left = (kWidth - draw_width) / 2;
    const int top = (kHeight - draw_height) / 2;

    PsramArray<uint8_t> scaled(static_cast<size_t>(draw_width) * draw_height);
    PsramArray<int32_t> error_a(kWidth + 2);
    PsramArray<int32_t> error_b(kWidth + 2);
    if (!scaled || !error_a || !error_b) {
        return ESP_ERR_NO_MEM;
    }

    // Box filter: each screen pixel is the mean of the picture pixels it covers, so a
    // large photo shrinks without aliasing and a small picture is simply enlarged.
    for (int dy = 0; dy < draw_height; ++dy) {
        const int y0 = dy * fit_height / draw_height;
        const int y1 = std::max(y0 + 1, (dy + 1) * fit_height / draw_height);
        for (int dx = 0; dx < draw_width; ++dx) {
            const int x0 = dx * fit_width / draw_width;
            const int x1 = std::max(x0 + 1, (dx + 1) * fit_width / draw_width);
            uint32_t sum = 0;
            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) {
                    sum += sample(x, y);
                }
            }
            scaled[static_cast<size_t>(dy) * draw_width + dx] =
                static_cast<uint8_t>(sum / static_cast<uint32_t>((y1 - y0) * (x1 - x0)));
        }
    }

    std::memset(bits, 0, static_cast<size_t>(kStrideBytes) * kHeight);
    std::memset(error_a.get(), 0, sizeof(int32_t) * (kWidth + 2));
    std::memset(error_b.get(), 0, sizeof(int32_t) * (kWidth + 2));
    int32_t* current = error_a.get();
    int32_t* next = error_b.get();
    for (int dy = 0; dy < draw_height; ++dy) {
        const bool left_to_right = (dy & 1) == 0;
        const int step = left_to_right ? 1 : -1;
        for (int i = 0; i < draw_width; ++i) {
            const int dx = left_to_right ? i : draw_width - 1 - i;
            const int value = scaled[static_cast<size_t>(dy) * draw_width + dx] + current[dx + 1];
            const bool black = value < 128;
            const int error = value - (black ? 0 : 255);
            if (black) {
                const int x = left + dx;
                bits[static_cast<size_t>(top + dy) * kStrideBytes + (x >> 3)] |=
                    static_cast<uint8_t>(0x80U >> (x & 7));
            }
            current[dx + 1 + step] += error * 7 / 16;
            next[dx + 1 - step] += error * 3 / 16;
            next[dx + 1] += error * 5 / 16;
            next[dx + 1 + step] += error / 16;
        }
        std::swap(current, next);
        std::memset(next, 0, sizeof(int32_t) * (kWidth + 2));
    }
    return ESP_OK;
}

esp_err_t DecodeBmp(const std::string& path, uint8_t* bits)
{
    FilePtr file(fopen(path.c_str(), "rb"));
    if (!file) {
        ESP_LOGW(kTag, "Cannot open %s", path.c_str());
        return ESP_ERR_NOT_FOUND;
    }

    BmpInfo info;
    esp_err_t err = ReadHeader(file.get(), &info);
    if (err != ESP_OK) {
        return err;
    }
    PsramArray<uint8_t> gray(static_cast<size_t>(info.width) * info.height);
    if (!gray) {
        ESP_LOGW(kTag, "No memory for a %dx%d picture", info.width, info.height);
        return ESP_ERR_NO_MEM;
    }
    err = ReadPixels(file.get(), info, gray.get());
    file.reset();
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(kTag, "Read %s (%dx%d, %d bpp)", path.c_str(), info.width, info.height, info.bpp);
    return RenderToBits(info, gray.get(), bits);
}

esp_err_t PrepareOnCard(const char* mount_point, void* context)
{
    auto* job = static_cast<Job*>(context);
    const std::vector<std::string> candidates = FindCandidates(mount_point);
    if (candidates.empty()) {
        // Not an SD error: returning ESP_OK keeps storage_service from remounting to retry.
        return ESP_OK;
    }

    // A file that cannot be decoded is skipped for the next one rather than dropping the
    // lock back to the clock.
    const size_t start = PickStartIndex(candidates);
    for (size_t i = 0; i < candidates.size(); ++i) {
        const std::string& path = candidates[(start + i) % candidates.size()];
        if (TryPicture(path)) {
            s_last_path = path;
            job->ready = true;
            break;
        }
    }
    return ESP_OK;
}

void PrepareWorker(void* arg)
{
    auto* job = static_cast<Job*>(arg);
    const esp_err_t err = storage_service::RunWithMountedFilesystem(&PrepareOnCard, job);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "SD card unavailable for the lock picture: %s", esp_err_to_name(err));
    }
    xSemaphoreGive(job->done);
    vTaskDeleteWithCaps(nullptr);
}

}  // namespace

const uint8_t* PrepareNext()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    // While the card is shared over USB the app has no filesystem at all. Otherwise
    // RunWithMountedFilesystem mounts it if light sleep left it unmounted.
    if (storage_service::IsUsbModeActive()) {
        return nullptr;
    }
    if (s_bits == nullptr) {
        s_bits = static_cast<uint8_t*>(heap_caps_malloc(static_cast<size_t>(kStrideBytes) * kHeight,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (s_bits == nullptr) {
            ESP_LOGW(kTag, "No memory for the lock picture");
            return nullptr;
        }
    }

    Job job;
    job.done = xSemaphoreCreateBinary();
    if (job.done == nullptr) {
        return nullptr;
    }
    if (xTaskCreatePinnedToCoreWithCaps(PrepareWorker, "lock_image", kWorkerStackBytes, &job,
                                        tskIDLE_PRIORITY + 2, nullptr,
                                        followup_task_config::kAppCore,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGW(kTag, "Failed to start the lock picture worker");
        vSemaphoreDelete(job.done);
        return nullptr;
    }
    // The worker always finishes: every SD failure path returns.
    xSemaphoreTake(job.done, portMAX_DELAY);
    vSemaphoreDelete(job.done);
    return job.ready ? s_bits : nullptr;
}

}  // namespace lock_image_runtime
