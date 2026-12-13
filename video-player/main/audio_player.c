#include <rg_system.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_audio_dec_reg.h"
#include "esp_audio_simple_dec.h"
#include "esp_mp3_dec.h"

#include "media_player.h"
#include "player_gui.h"

#define AUDIO_READ_CHUNK        4096
#define AUDIO_SUBMIT_FRAMES     256
#define MP3_OUTPUT_BUFFER_SIZE  4608
#define AUDIO_TOAST_TIMEOUT_US  1200000LL
#define AUDIO_PROGRESS_INTERVAL 500000LL
#define AUDIO_DRAIN_MS          500

#define WAV_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

typedef struct {
    FILE *file;
    bool is_mp3;
    bool mp3_registered;
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample; // WAV only
    uint32_t block_align;     // WAV only
    uint32_t data_offset;
    uint32_t data_size;
    uint64_t total_frames;
    uint64_t submitted_frames;
    esp_audio_simple_dec_handle_t decoder;
    uint8_t *decoder_output;
    uint32_t decoder_output_size;
    bool decoder_info_ready;
} audio_source_t;

typedef struct {
    bool paused;
    bool exit_requested;
    int64_t last_draw;
    int64_t toast_hide_at;
    uint32_t last_buttons;
    char toast[48];
} audio_ui_t;

typedef struct {
    uint32_t frame_size;
    uint32_t samples;
    uint32_t sample_rate;
    uint32_t bitrate_kbps;
    uint8_t channels;
    bool valid;
} mp3_frame_t;

static uint32_t read_le16(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8);
}

static uint32_t read_le32(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static uint32_t mp3_syncsafe(const uint8_t *data)
{
    return ((uint32_t)(data[0] & 0x7F) << 21) |
           ((uint32_t)(data[1] & 0x7F) << 14) |
           ((uint32_t)(data[2] & 0x7F) << 7) |
           ((uint32_t)(data[3] & 0x7F));
}

static bool mp3_parse_frame(const uint8_t *data, size_t size, mp3_frame_t *frame)
{
    static const uint16_t mpeg1_bitrates[3][16] = {
        {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0},
        {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0},
        {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0},
    };
    static const uint16_t mpeg2_bitrates[3][16] = {
        {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0},
        {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0},
        {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0},
    };
    static const uint32_t base_sample_rates[3] = {44100, 48000, 32000};

    memset(frame, 0, sizeof(*frame));
    if (size < 4)
        return false;

    const uint32_t header = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
                            ((uint32_t)data[2] << 8) | data[3];
    const uint8_t version = (header >> 19) & 3U;   // 3=MPEG1, 2=MPEG2, 0=MPEG2.5
    const uint8_t layer_bits = (header >> 17) & 3U; // 3=Layer I, 2=Layer II, 1=Layer III
    const uint8_t bitrate_index = (header >> 12) & 15U;
    const uint8_t rate_index = (header >> 10) & 3U;
    const uint8_t padding = (header >> 9) & 1U;
    const uint8_t channel_mode = (header >> 6) & 3U;

    if ((header & 0xFFE00000U) != 0xFFE00000U || version == 1 || layer_bits == 0 ||
        bitrate_index == 0 || bitrate_index == 15 || rate_index == 3) {
        return false;
    }

    const uint8_t layer = 3U - layer_bits; // 0=Layer I, 1=Layer II, 2=Layer III
    const uint32_t bitrate_kbps = version == 3
        ? mpeg1_bitrates[layer][bitrate_index]
        : mpeg2_bitrates[layer][bitrate_index];
    uint32_t sample_rate = base_sample_rates[rate_index];
    if (version == 2) sample_rate /= 2;
    if (version == 0) sample_rate /= 4;
    if (!bitrate_kbps || !sample_rate)
        return false;

    uint32_t frame_size;
    uint32_t samples;
    if (layer == 0) {
        frame_size = ((12U * bitrate_kbps * 1000U) / sample_rate + padding) * 4U;
        samples = 384;
    } else if (layer == 1) {
        frame_size = (144U * bitrate_kbps * 1000U) / sample_rate + padding;
        samples = 1152;
    } else if (version == 3) {
        frame_size = (144U * bitrate_kbps * 1000U) / sample_rate + padding;
        samples = 1152;
    } else {
        frame_size = (72U * bitrate_kbps * 1000U) / sample_rate + padding;
        samples = 576;
    }

    frame->frame_size = frame_size;
    frame->samples = samples;
    frame->sample_rate = sample_rate;
    frame->bitrate_kbps = bitrate_kbps;
    frame->channels = channel_mode == 3 ? 1 : 2;
    frame->valid = frame_size >= 4;
    return frame->valid;
}

static long audio_file_size(FILE *file)
{
    long position = ftell(file);
    if (position < 0)
        position = 0;
    if (fseek(file, 0, SEEK_END) != 0)
        return -1;
    long size = ftell(file);
    fseek(file, position, SEEK_SET);
    return size;
}

static bool audio_open_wav(audio_source_t *source, const char *path)
{
    memset(source, 0, sizeof(*source));
    source->file = fopen(path, "rb");
    if (!source->file) {
        RG_LOGE("Unable to open WAV file: %s", path);
        return false;
    }

    const long file_size = audio_file_size(source->file);
    if (file_size < 44) {
        RG_LOGE("WAV file too small");
        return false;
    }

    uint8_t header[12];
    fseek(source->file, 0, SEEK_SET);
    if (fread(header, 1, sizeof(header), source->file) != sizeof(header) ||
        read_le32(header) != WAV_FOURCC('R', 'I', 'F', 'F') ||
        read_le32(header + 8) != WAV_FOURCC('W', 'A', 'V', 'E')) {
        RG_LOGE("Invalid WAV header");
        return false;
    }

    bool have_format = false;
    bool have_data = false;
    uint32_t format_tag = 0;

    while (!have_data || !have_format) {
        uint8_t chunk[8];
        if (fread(chunk, 1, sizeof(chunk), source->file) != sizeof(chunk))
            break;

        const uint32_t id = read_le32(chunk);
        const uint32_t size = read_le32(chunk + 4);
        const long chunk_data = ftell(source->file);
        if (chunk_data < 0 || chunk_data > file_size)
            break;

        if (id == WAV_FOURCC('f', 'm', 't', ' ')) {
            uint8_t format[40];
            size_t to_read = size < sizeof(format) ? size : sizeof(format);
            memset(format, 0, sizeof(format));
            if (fread(format, 1, to_read, source->file) != to_read)
                break;

            format_tag = read_le16(format);
            source->channels = (uint16_t)read_le16(format + 2);
            source->sample_rate = read_le32(format + 4);
            source->block_align = read_le16(format + 12);
            source->bits_per_sample = (uint16_t)read_le16(format + 14);

            if (format_tag == 0xFFFE && to_read >= 26)
                format_tag = read_le16(format + 24); // first word of the SubFormat GUID

            have_format = true;
        } else if (id == WAV_FOURCC('d', 'a', 't', 'a')) {
            source->data_offset = (uint32_t)chunk_data;
            source->data_size = size;
            if (size == 0xFFFFFFFFU || (long)size > file_size - chunk_data)
                source->data_size = (uint32_t)(file_size - chunk_data);
            have_data = true;
        }

        long next = chunk_data + (long)size + (size & 1U);
        if (next <= chunk_data || next > file_size)
            break;
        if (fseek(source->file, next, SEEK_SET) != 0)
            break;
    }

    if (!have_format || !have_data || format_tag != 1) {
        RG_LOGE("Unsupported WAV format (tag=%lu)", (unsigned long)format_tag);
        return false;
    }
    if (source->channels < 1 || source->channels > 2 ||
        (source->bits_per_sample != 8 && source->bits_per_sample != 16 &&
         source->bits_per_sample != 24 && source->bits_per_sample != 32) ||
        source->sample_rate < 8000 || source->sample_rate > 96000) {
        RG_LOGE("Unsupported WAV parameters");
        return false;
    }

    source->block_align = source->channels * (source->bits_per_sample / 8);
    if (!source->block_align || !source->data_size) {
        RG_LOGE("Empty WAV data");
        return false;
    }

    source->total_frames = source->data_size / source->block_align;
    source->is_mp3 = false;
    RG_LOGI("WAV: %lu Hz, %u ch, %u-bit, %lu frames",
            (unsigned long)source->sample_rate, (unsigned)source->channels,
            (unsigned)source->bits_per_sample, (unsigned long)source->total_frames);
    return true;
}

static bool audio_open_mp3(audio_source_t *source, const char *path)
{
    memset(source, 0, sizeof(*source));
    source->file = fopen(path, "rb");
    if (!source->file) {
        RG_LOGE("Unable to open MP3 file: %s", path);
        return false;
    }

    const long file_size = audio_file_size(source->file);
    if (file_size < 128) {
        RG_LOGE("MP3 file too small");
        return false;
    }

    uint32_t audio_offset = 0;
    uint8_t id3[10];
    fseek(source->file, 0, SEEK_SET);
    if (fread(id3, 1, sizeof(id3), source->file) == sizeof(id3) &&
        memcmp(id3, "ID3", 3) == 0) {
        // ID3v2.2 stores a plain 3-byte tag size; v2.3/v2.4 use syncsafe sizes.
        uint32_t tag_size = id3[3] == 2
            ? ((uint32_t)id3[6] << 16) | ((uint32_t)id3[7] << 8) | id3[8]
            : mp3_syncsafe(id3 + 6);
        audio_offset = 10 + tag_size;
        if (id3[3] >= 4 && (id3[5] & 0x10))
            audio_offset += 10; // ID3v2.4 footer
        if (audio_offset >= (uint32_t)file_size)
            audio_offset = 0;
    }

    uint8_t *buffer = malloc(8192);
    if (!buffer) {
        RG_LOGE("MP3 scan buffer allocation failed");
        return false;
    }

    fseek(source->file, audio_offset, SEEK_SET);
    size_t available = fread(buffer, 1, 8192, source->file);
    mp3_frame_t frame;
    size_t frame_offset = 0;
    bool found = false;

    for (size_t i = 0; i + 4 <= available; ++i) {
        if (mp3_parse_frame(buffer + i, available - i, &frame)) {
            frame_offset = i;
            found = true;
            break;
        }
    }
    free(buffer);

    if (!found) {
        RG_LOGE("No MP3 frame found");
        return false;
    }

    audio_offset += (uint32_t)frame_offset;

    uint32_t audio_bytes = (uint32_t)file_size - audio_offset;
    if (audio_bytes > 128) {
        uint8_t tag[3];
        fseek(source->file, file_size - 128, SEEK_SET);
        if (fread(tag, 1, sizeof(tag), source->file) == sizeof(tag) &&
            memcmp(tag, "TAG", 3) == 0) {
            audio_bytes -= 128;
        }
    }

    source->is_mp3 = true;
    source->sample_rate = frame.sample_rate;
    source->channels = frame.channels;
    source->data_offset = audio_offset;
    source->data_size = audio_bytes;

    const double seconds = (double)audio_bytes * 8.0 / (frame.bitrate_kbps * 1000.0);
    source->total_frames = (uint64_t)(seconds * frame.sample_rate);

    fseek(source->file, audio_offset, SEEK_SET);
    RG_LOGI("MP3: %lu Hz, %u ch, %lu kbps, ~%lu frames",
            (unsigned long)source->sample_rate, (unsigned)source->channels,
            (unsigned long)frame.bitrate_kbps, (unsigned long)source->total_frames);
    return true;
}

static bool audio_mp3_decoder_open(audio_source_t *source)
{
    esp_audio_err_t error = esp_mp3_dec_register();
    if (error != ESP_AUDIO_ERR_OK) {
        RG_LOGE("MP3 decoder registration failed: %d", error);
        return false;
    }
    source->mp3_registered = true;

    esp_audio_simple_dec_cfg_t config = {
        .dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3,
        .dec_cfg = NULL,
        .cfg_size = 0,
        .use_frame_dec = false,
    };
    error = esp_audio_simple_dec_open(&config, &source->decoder);
    if (error != ESP_AUDIO_ERR_OK) {
        RG_LOGE("MP3 decoder open failed: %d", error);
        esp_audio_dec_unregister(ESP_AUDIO_TYPE_MP3);
        source->mp3_registered = false;
        return false;
    }

    source->decoder_output_size = MP3_OUTPUT_BUFFER_SIZE;
    source->decoder_output = malloc(source->decoder_output_size);
    if (!source->decoder_output) {
        RG_LOGE("MP3 output buffer allocation failed");
        return false;
    }
    return true;
}

static void audio_mp3_decoder_close(audio_source_t *source)
{
    if (source->decoder) {
        esp_audio_simple_dec_close(source->decoder);
        source->decoder = NULL;
    }
    free(source->decoder_output);
    source->decoder_output = NULL;
    source->decoder_output_size = 0;
    if (source->mp3_registered) {
        esp_audio_dec_unregister(ESP_AUDIO_TYPE_MP3);
        source->mp3_registered = false;
    }
}

static int16_t pcm_sample_to_s16(const uint8_t *sample, uint16_t bits_per_sample)
{
    switch (bits_per_sample) {
        case 8:
            return (int16_t)(((int)sample[0] - 128) * 256);
        case 16:
            return (int16_t)read_le16(sample);
        case 24: {
            int32_t value = (int32_t)((uint32_t)sample[0] |
                                      ((uint32_t)sample[1] << 8) |
                                      ((uint32_t)sample[2] << 16));
            if (value & 0x00800000) value -= 0x01000000;
            return (int16_t)(value >> 8);
        }
        case 32:
            return (int16_t)((int32_t)read_le32(sample) >> 16);
        default:
            return 0;
    }
}

static void audio_submit_pcm(audio_source_t *source, const uint8_t *data, uint32_t size)
{
    if (!source->block_align || !source->bits_per_sample)
        return;

    const uint32_t bytes_per_sample = source->bits_per_sample / 8;
    uint32_t frames = size / source->block_align;
    rg_audio_frame_t batch[AUDIO_SUBMIT_FRAMES];

    while (frames) {
        uint32_t count = frames > AUDIO_SUBMIT_FRAMES ? AUDIO_SUBMIT_FRAMES : frames;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t *frame = data + (size_t)i * source->block_align;
            int16_t left = pcm_sample_to_s16(frame, source->bits_per_sample);
            int16_t right = source->channels > 1
                ? pcm_sample_to_s16(frame + bytes_per_sample, source->bits_per_sample)
                : left;
            batch[i].left = left;
            batch[i].right = right;
        }
        rg_audio_submit(batch, count);
        source->submitted_frames += count;
        data += (size_t)count * source->block_align;
        frames -= count;
    }
}

static void audio_submit_s16(audio_source_t *source, const uint8_t *data, uint32_t size,
                             uint8_t channels)
{
    if (channels < 1 || channels > 2)
        return;

    const uint32_t bytes_per_frame = channels * sizeof(int16_t);
    uint32_t frames = size / bytes_per_frame;
    rg_audio_frame_t batch[AUDIO_SUBMIT_FRAMES];

    while (frames) {
        uint32_t count = frames > AUDIO_SUBMIT_FRAMES ? AUDIO_SUBMIT_FRAMES : frames;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t *frame = data + (size_t)i * bytes_per_frame;
            int16_t left = (int16_t)read_le16(frame);
            int16_t right = channels > 1 ? (int16_t)read_le16(frame + 2) : left;
            batch[i].left = left;
            batch[i].right = right;
        }
        rg_audio_submit(batch, count);
        source->submitted_frames += count;
        data += (size_t)count * bytes_per_frame;
        frames -= count;
    }
}

static void audio_set_toast(audio_ui_t *ui, int64_t now, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(ui->toast, sizeof(ui->toast), format, args);
    va_end(args);
    ui->toast_hide_at = now + AUDIO_TOAST_TIMEOUT_US;
}

static void audio_draw(rg_surface_t *surface, const audio_source_t *source,
                       const char *path, const audio_ui_t *ui)
{
    const int width = surface->width;
    const int height = surface->height;
    const int panel_height = 72;
    const int panel_y = height - panel_height;
    const int track_x = 16;
    const int track_width = width - 32;
    const int track_y = height - 47;

    uint32_t progress_width = 0;
    if (source->total_frames)
        progress_width = (uint32_t)((uint64_t)track_width * source->submitted_frames /
                                    source->total_frames);
    if (progress_width > (uint32_t)track_width) progress_width = track_width;

    uint64_t elapsed_seconds = source->sample_rate
        ? source->submitted_frames / source->sample_rate : 0;
    uint64_t total_seconds = source->sample_rate
        ? source->total_frames / source->sample_rate : 0;

    char elapsed[32];
    char duration[32];
    char time_text[72];
    player_format_time(elapsed, sizeof(elapsed), elapsed_seconds);
    if (source->total_frames)
        player_format_time(duration, sizeof(duration), total_seconds);
    else
        snprintf(duration, sizeof(duration), "--:--");
    snprintf(time_text, sizeof(time_text), "%s / %s", elapsed, duration);

    player_fill_rect(surface, 0, 0, width, height, C_BLACK);
    player_fill_rect(surface, 0, 0, width, 28, PLAYER_COLOR_PANEL);
    player_fill_rect(surface, 0, panel_y, width, panel_height, PLAYER_COLOR_PANEL);
    player_draw_music_icon(surface, width / 2, height / 2 - 26, ui->paused);

    player_fill_rect(surface, track_x, track_y, track_width, 4, PLAYER_COLOR_TRACK);
    if (progress_width)
        player_fill_rect(surface, track_x, track_y, progress_width, 4, PLAYER_COLOR_ACCENT);
    player_fill_rect(surface, track_x + (int)progress_width - 2, track_y - 2, 5, 8,
                     PLAYER_COLOR_ACCENT);

    rg_gui_set_surface(surface);
    rg_gui_draw_text(10, 6, width - 20, player_filename(path), C_WHITE,
                     PLAYER_COLOR_PANEL, RG_TEXT_ALIGN_LEFT);
    if (!ui->toast[0])
        rg_gui_draw_text(10, height / 2 + 30, width - 20, ui->paused ? "Paused" : "Playing",
                         ui->paused ? C_LIGHT_GRAY : C_WHITE, C_BLACK, RG_TEXT_ALIGN_CENTER);
    rg_gui_draw_text(track_x, height - 37, track_width, time_text, C_WHITE,
                     PLAYER_COLOR_PANEL, RG_TEXT_ALIGN_LEFT | RG_TEXT_MONOSPACE);
    rg_gui_draw_text(track_x, height - 19, track_width,
                     ui->paused ? "A Play  ^/v Vol  B Back" : "A Pause  ^/v Vol  B Back",
                     C_LIGHT_GRAY, PLAYER_COLOR_PANEL, RG_TEXT_ALIGN_CENTER);
    rg_gui_set_surface(NULL);

    if (ui->toast[0] && rg_system_timer() < ui->toast_hide_at)
        player_draw_toast(surface, panel_y, ui->toast);

    rg_display_submit(surface, 0);
}

static void audio_tick(rg_surface_t *surface, audio_source_t *source, const char *path,
                       audio_ui_t *ui, bool force_redraw)
{
    const int64_t now = rg_system_timer();
    const uint32_t joystick = rg_input_read_gamepad();
    const uint32_t pressed = joystick & ~ui->last_buttons;
    ui->last_buttons = joystick;

    if (pressed) {
        if (pressed & RG_KEY_B) {
            ui->exit_requested = true;
            return;
        }

        if (pressed & (RG_KEY_A | RG_KEY_START)) {
            ui->paused = !ui->paused;
            /* Stop the I2S DMA from repeating the last buffer while paused. */
            rg_audio_set_mute(ui->paused);
            audio_set_toast(ui, now, ui->paused ? "Paused" : "Playing");
            force_redraw = true;
        }

        if (pressed & (RG_KEY_UP | RG_KEY_DOWN)) {
            int volume = rg_audio_get_volume();
            volume += (pressed & RG_KEY_UP) ? 5 : -5;
            if (volume < 0) volume = 0;
            if (volume > 100) volume = 100;
            rg_audio_set_volume(volume);
            audio_set_toast(ui, now, "Volume %d%%", rg_audio_get_volume());
            force_redraw = true;
        }

        if (pressed & (RG_KEY_MENU | RG_KEY_OPTION)) {
            const bool was_paused = ui->paused;
            ui->paused = true; // Stop feeding the sink while the menu is open.
            if (pressed & RG_KEY_MENU)
                rg_gui_game_menu();
            else
                rg_gui_options_menu();
            ui->paused = was_paused;
            ui->last_buttons = rg_input_read_gamepad();
            force_redraw = true;
        }
    }

    if (ui->toast[0] && now >= ui->toast_hide_at) {
        ui->toast[0] = 0;
        force_redraw = true;
    }

    if (force_redraw || now - ui->last_draw >= AUDIO_PROGRESS_INTERVAL) {
        audio_draw(surface, source, path, ui);
        ui->last_draw = now;
    }
}

static bool audio_mp3_decode(audio_source_t *source, uint8_t *data, uint32_t size, bool eos)
{
    esp_audio_simple_dec_raw_t raw = {
        .buffer = data,
        .len = size,
        .eos = eos,
    };

    while (raw.len) {
        esp_audio_simple_dec_out_t output = {
            .buffer = source->decoder_output,
            .len = source->decoder_output_size,
        };
        esp_audio_err_t error = esp_audio_simple_dec_process(source->decoder, &raw, &output);

        if (error == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH &&
            output.needed_size > source->decoder_output_size) {
            uint8_t *larger = realloc(source->decoder_output, output.needed_size);
            if (!larger) {
                RG_LOGE("MP3 output buffer resize to %lu bytes failed",
                        (unsigned long)output.needed_size);
                return false;
            }
            source->decoder_output = larger;
            source->decoder_output_size = output.needed_size;
            continue;
        }
        if (error != ESP_AUDIO_ERR_OK) {
            RG_LOGE("MP3 decode failed: %d", error);
            return false;
        }

        if (output.decoded_size) {
            if (!source->decoder_info_ready) {
                esp_audio_simple_dec_info_t info;
                memset(&info, 0, sizeof(info));
                error = esp_audio_simple_dec_get_info(source->decoder, &info);
                if (error != ESP_AUDIO_ERR_OK || info.bits_per_sample != 16 ||
                    !info.sample_rate || (info.channel != 1 && info.channel != 2)) {
                    RG_LOGE("Invalid decoded MP3 format: error=%d, %lu Hz, %u ch, %u-bit",
                            error, (unsigned long)info.sample_rate, (unsigned)info.channel,
                            (unsigned)info.bits_per_sample);
                    return false;
                }
                source->sample_rate = info.sample_rate;
                source->channels = info.channel;
                if ((int)info.sample_rate != rg_audio_get_sample_rate())
                    rg_audio_set_sample_rate(info.sample_rate);
                source->decoder_info_ready = true;
                RG_LOGI("MP3 audio ready: %lu Hz, %u ch, %lu bps",
                        (unsigned long)info.sample_rate, (unsigned)info.channel,
                        (unsigned long)info.bitrate);
            }
            audio_submit_s16(source, output.buffer, output.decoded_size, source->channels);
        }

        if (!raw.consumed || raw.consumed > raw.len) {
            RG_LOGE("MP3 decoder reported invalid consumed size");
            return false;
        }
        raw.buffer += raw.consumed;
        raw.len -= raw.consumed;
    }
    return true;
}

static int audio_play_wav(audio_source_t *source, rg_surface_t *surface, const char *path,
                          audio_ui_t *ui)
{
    uint8_t *buffer = malloc(AUDIO_READ_CHUNK);
    if (!buffer) {
        RG_LOGE("WAV read buffer allocation failed");
        return -1;
    }

    fseek(source->file, source->data_offset, SEEK_SET);
    uint32_t remaining = source->data_size;
    int result = 0;

    while (remaining && !ui->exit_requested) {
        if (ui->paused) {
            audio_tick(surface, source, path, ui, false);
            rg_task_delay(15);
            continue;
        }

        uint32_t want = remaining < AUDIO_READ_CHUNK ? remaining : AUDIO_READ_CHUNK;
        size_t got = fread(buffer, 1, want, source->file);
        if (!got)
            break;

        audio_submit_pcm(source, buffer, (uint32_t)got);
        remaining -= (uint32_t)got;
        audio_tick(surface, source, path, ui, false);
    }

    free(buffer);
    return result;
}

static int audio_play_mp3(audio_source_t *source, rg_surface_t *surface, const char *path,
                          audio_ui_t *ui)
{
    uint8_t *buffer = malloc(AUDIO_READ_CHUNK);
    if (!buffer) {
        RG_LOGE("MP3 read buffer allocation failed");
        return -1;
    }

    fseek(source->file, source->data_offset, SEEK_SET);
    uint32_t remaining = source->data_size;
    int result = 0;

    while (remaining && !ui->exit_requested) {
        if (ui->paused) {
            audio_tick(surface, source, path, ui, false);
            rg_task_delay(15);
            continue;
        }

        uint32_t want = remaining < AUDIO_READ_CHUNK ? remaining : AUDIO_READ_CHUNK;
        size_t got = fread(buffer, 1, want, source->file);
        if (!got)
            break;

        remaining -= (uint32_t)got;
        if (!audio_mp3_decode(source, buffer, (uint32_t)got, remaining == 0)) {
            result = -1;
            break;
        }
        audio_tick(surface, source, path, ui, false);
    }

    free(buffer);
    return result;
}

int media_play_audio(rg_surface_t *surface, const char *path)
{
    if (!surface || !path)
        return -1;

    player_show_status(surface, "Loading audio...");

    audio_source_t source;
    memset(&source, 0, sizeof(source));

    const bool is_wav = rg_extension_match(path, "wav");
    const bool opened = is_wav ? audio_open_wav(&source, path)
                               : audio_open_mp3(&source, path);
    if (!opened) {
        if (source.file)
            fclose(source.file);
        rg_gui_alert("Music", "Unable to open this audio file.");
        return -1;
    }

    const int sample_rate = source.sample_rate ? (int)source.sample_rate : 44100;
    rg_audio_init(sample_rate);

    if (source.is_mp3 && !audio_mp3_decoder_open(&source)) {
        audio_mp3_decoder_close(&source);
        fclose(source.file);
        rg_audio_deinit();
        rg_gui_alert("Music", "Unable to start the MP3 decoder.");
        return -1;
    }

    audio_ui_t ui;
    memset(&ui, 0, sizeof(ui));
    ui.last_buttons = rg_input_read_gamepad();
    ui.last_draw = rg_system_timer();
    audio_draw(surface, &source, path, &ui);

    int result = source.is_mp3 ? audio_play_mp3(&source, surface, path, &ui)
                               : audio_play_wav(&source, surface, path, &ui);

    // Give the samples already queued in the DAC time to reach the speaker.
    if (result == 0 && !ui.exit_requested) {
        int64_t deadline = rg_system_timer() + (int64_t)AUDIO_DRAIN_MS * 1000;
        while (rg_system_timer() < deadline && !ui.exit_requested) {
            audio_tick(surface, &source, path, &ui, false);
            rg_task_delay(20);
        }
    }

    audio_mp3_decoder_close(&source);
    if (source.file)
        fclose(source.file);
    rg_audio_set_mute(false);
    rg_audio_deinit();

    if (result != 0 && !ui.exit_requested)
        rg_gui_alert("Music", "Playback failed.");

    RG_LOGI("Audio playback finished: %lu/%lu frames",
            (unsigned long)source.submitted_frames, (unsigned long)source.total_frames);
    return result;
}
