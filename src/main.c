#define COBJMACROS

#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "mmdevapi.lib")

typedef struct LimiterSettings {
    float threshold_db;
    float attack_ms;
    float release_ms;
    float makeup_db;
} LimiterSettings;

typedef struct LimiterState {
    float envelope;
    float attack_coeff;
    float release_coeff;
    float threshold_linear;
    float makeup_linear;
} LimiterState;

typedef struct LogQueue LogQueue;

typedef struct LimiterMetrics {
    double sample_rate;
    UINT64 total_frames_processed;
    UINT32 frames_in_current_window;
    float max_sample_in_window;
    UINT32 threshold_crossings_in_window;
    UINT64 windows_processed;
    int was_above_threshold;
    LogQueue *log_queue;
} LimiterMetrics;

typedef struct AppConfig {
    int list_devices;
    int capture_index;
    int render_index;
    LimiterSettings limiter;
} AppConfig;

#define LOG_QUEUE_CAPACITY 1024

typedef enum LogEventType {
    LOG_EVENT_WINDOW,
    LOG_EVENT_WINDOW_PARTIAL
} LogEventType;

typedef struct LogEvent {
    LogEventType type;
    double time_start;
    double time_end;
    float value_db;
    UINT32 crossings;
} LogEvent;

struct LogQueue {
    LogEvent events[LOG_QUEUE_CAPACITY];
    UINT32 head;
    UINT32 tail;
    volatile LONG dropped;
    HANDLE event;
    CRITICAL_SECTION lock;
};

typedef struct AudioPipeline {
    IMMDeviceEnumerator *enumerator;
    IMMDevice *capture_device;
    IMMDevice *render_device;
    IAudioClient *capture_client;
    IAudioClient *render_client;
    IAudioCaptureClient *capture_reader;
    IAudioRenderClient *render_writer;
    WAVEFORMATEX *capture_format;
    WAVEFORMATEX *render_format;
    const WAVEFORMATEX *render_active_format;
    UINT32 capture_buffer_frames;
    UINT32 render_buffer_frames;
    HANDLE capture_event;
    HANDLE render_event;
    LimiterState limiter_state;
    LimiterMetrics limiter_metrics;
    LogQueue log_queue;
    HANDLE log_thread;
    BOOL log_thread_running;
    BOOL log_queue_initialized;
} AudioPipeline;

static volatile LONG g_should_stop = 0;

static BOOL log_queue_init(LogQueue *queue);
static void log_queue_destroy(LogQueue *queue);
static void log_queue_push(LogQueue *queue, const LogEvent *event);
static int log_queue_pop(LogQueue *queue, LogEvent *event);
static BOOL log_queue_is_empty(LogQueue *queue);
static DWORD WINAPI log_thread_proc(LPVOID param);

static void print_usage(void);
static int parse_args(int argc, char **argv, AppConfig *config);
static HRESULT list_render_devices(IMMDeviceEnumerator *enumerator);
static HRESULT get_device_by_index(IMMDeviceEnumerator *enumerator, EDataFlow flow, DWORD index, IMMDevice **device);
static int run_pipeline(const AppConfig *config);

static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        InterlockedExchange(&g_should_stop, 1);
        return TRUE;
    }
    return FALSE;
}

static void log_hresult(const char *message, HRESULT hr) {
    char buffer[512];
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   NULL,
                   hr,
                   MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                   buffer,
                   sizeof(buffer),
                   NULL);
    fprintf(stderr, "%s: 0x%08lx (%s)\n", message, hr, buffer);
}

static BOOL log_queue_init(LogQueue *queue) {
    if (!queue) {
        return FALSE;
    }
    queue->head = 0;
    queue->tail = 0;
    queue->dropped = 0;
    InitializeCriticalSection(&queue->lock);
    queue->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!queue->event) {
        DeleteCriticalSection(&queue->lock);
        return FALSE;
    }
    return TRUE;
}

static void log_queue_destroy(LogQueue *queue) {
    if (!queue) {
        return;
    }
    if (queue->event) {
        CloseHandle(queue->event);
        queue->event = NULL;
    }
    DeleteCriticalSection(&queue->lock);
}

static void log_queue_push(LogQueue *queue, const LogEvent *event) {
    if (!queue || !event || !queue->event) {
        return;
    }
    if (!TryEnterCriticalSection(&queue->lock)) {
        InterlockedIncrement(&queue->dropped);
        return;
    }

    UINT32 next = (queue->head + 1U) % LOG_QUEUE_CAPACITY;
    if (next == queue->tail) {
        InterlockedIncrement(&queue->dropped);
    } else {
        queue->events[queue->head] = *event;
        queue->head = next;
        SetEvent(queue->event);
    }

    LeaveCriticalSection(&queue->lock);
}

static int log_queue_pop(LogQueue *queue, LogEvent *event) {
    int has_event = 0;
    if (!queue || !event) {
        return 0;
    }

    EnterCriticalSection(&queue->lock);
    if (queue->head != queue->tail) {
        *event = queue->events[queue->tail];
        queue->tail = (queue->tail + 1U) % LOG_QUEUE_CAPACITY;
        has_event = 1;
    }
    LeaveCriticalSection(&queue->lock);

    return has_event;
}

static BOOL log_queue_is_empty(LogQueue *queue) {
    BOOL empty = TRUE;
    if (!queue) {
        return TRUE;
    }
    EnterCriticalSection(&queue->lock);
    empty = (queue->head == queue->tail);
    LeaveCriticalSection(&queue->lock);
    return empty;
}

static void log_event_print(const LogEvent *event) {
    if (!event) {
        return;
    }

    switch (event->type) {
    case LOG_EVENT_WINDOW:
        fprintf(stdout, "[Limiter] Window %.2f-%.2f s: max=%.2f dB, threshold crossings=%u\n",
                event->time_start,
                event->time_end,
                event->value_db,
                event->crossings);
        break;
    case LOG_EVENT_WINDOW_PARTIAL:
        fprintf(stdout, "[Limiter] Window %.2f-%.2f s (partial): max=%.2f dB, threshold crossings=%u\n",
                event->time_start,
                event->time_end,
                event->value_db,
                event->crossings);
        break;
    default:
        break;
    }
}

static DWORD WINAPI log_thread_proc(LPVOID param) {
    LogQueue *queue = (LogQueue *)param;
    if (!queue) {
        return 0;
    }

    for (;;) {
        LogEvent event;
        while (log_queue_pop(queue, &event)) {
            log_event_print(&event);
        }

        LONG dropped_count = InterlockedExchange(&queue->dropped, 0);
        if (dropped_count > 0) {
            fprintf(stdout, "[Limiter] Dropped %ld log events due to queue overflow\n", dropped_count);
        }

        if (InterlockedCompareExchange(&g_should_stop, 0, 0) && log_queue_is_empty(queue)) {
            break;
        }

        DWORD wait = WaitForSingleObject(queue->event, 100);
        if (wait == WAIT_FAILED) {
            fprintf(stderr, "Log thread wait failed: %lu\n", GetLastError());
            break;
        }
    }

    LogEvent event;
    while (log_queue_pop(queue, &event)) {
        log_event_print(&event);
    }

    LONG dropped_remaining = InterlockedExchange(&queue->dropped, 0);
    if (dropped_remaining > 0) {
        fprintf(stdout, "[Limiter] Dropped %ld log events due to queue overflow\n", dropped_remaining);
    }

    return 0;
}

static void limiter_prepare(LimiterState *state, const LimiterSettings *settings, float sample_rate) {
    memset(state, 0, sizeof(*state));
    float attack_ms = settings->attack_ms <= 0.0f ? 0.1f : settings->attack_ms;
    float release_ms = settings->release_ms <= 0.0f ? 0.1f : settings->release_ms;
    float attack_seconds = attack_ms / 1000.0f;
    float release_seconds = release_ms / 1000.0f;

    state->attack_coeff = expf(-1.0f / (sample_rate * attack_seconds));
    state->release_coeff = expf(-1.0f / (sample_rate * release_seconds));
    state->threshold_linear = powf(10.0f, settings->threshold_db / 20.0f);
    state->makeup_linear = powf(10.0f, settings->makeup_db / 20.0f);
    state->envelope = 0.0f;
}

static void limiter_metrics_init(LimiterMetrics *metrics, float sample_rate, LogQueue *queue) {
    metrics->sample_rate = sample_rate;
    metrics->total_frames_processed = 0;
    metrics->frames_in_current_window = 0;
    metrics->max_sample_in_window = 0.0f;
    metrics->threshold_crossings_in_window = 0;
    metrics->windows_processed = 0;
    metrics->was_above_threshold = 0;
    metrics->log_queue = queue;
}

static void limiter_metrics_log_window(LimiterMetrics *metrics,
                                       double start_seconds,
                                       double end_seconds,
                                       float max_db,
                                       UINT32 crossings,
                                       BOOL partial) {
    if (!metrics) {
        return;
    }

    if (metrics->log_queue) {
        LogEvent event;
        event.type = partial ? LOG_EVENT_WINDOW_PARTIAL : LOG_EVENT_WINDOW;
        event.time_start = start_seconds;
        event.time_end = end_seconds;
        event.value_db = max_db;
        event.crossings = crossings;
        log_queue_push(metrics->log_queue, &event);
    } else {
        if (partial) {
            fprintf(stdout,
                    "[Limiter] Window %.2f-%.2f s (partial): max=%.2f dB, threshold crossings=%u\n",
                    start_seconds,
                    end_seconds,
                    max_db,
                    crossings);
        } else {
            fprintf(stdout,
                    "[Limiter] Window %.2f-%.2f s: max=%.2f dB, threshold crossings=%u\n",
                    start_seconds,
                    end_seconds,
                    max_db,
                    crossings);
        }
    }
}

static void limiter_process_buffer(LimiterState *state, LimiterMetrics *metrics, float *samples, UINT32 frames, UINT32 channels) {
    if (channels == 0) {
        return;
    }

    for (UINT32 frame = 0; frame < frames; ++frame) {
        float peak = 0.0f;
        UINT32 base = frame * channels;
        for (UINT32 ch = 0; ch < channels; ++ch) {
            float value = samples[base + ch];
            float abs_value = fabsf(value);
            if (abs_value > peak) {
                peak = abs_value;
            }
        }

        if (metrics) {
            if (peak > metrics->max_sample_in_window) {
                metrics->max_sample_in_window = peak;
            }

            int above_threshold = peak > state->threshold_linear;
            if (above_threshold && !metrics->was_above_threshold) {
                metrics->threshold_crossings_in_window++;
                metrics->was_above_threshold = 1;
            } else if (!above_threshold && metrics->was_above_threshold) {
                metrics->was_above_threshold = 0;
            }
        }

        if (peak > state->envelope) {
            state->envelope = state->attack_coeff * state->envelope + (1.0f - state->attack_coeff) * peak;
        } else {
            state->envelope = state->release_coeff * state->envelope + (1.0f - state->release_coeff) * peak;
        }

        float gain = 1.0f;
        if (state->envelope > state->threshold_linear && state->envelope > 1e-9f) {
            gain = state->threshold_linear / state->envelope;
        }
        gain *= state->makeup_linear;

        for (UINT32 ch = 0; ch < channels; ++ch) {
            float sample = samples[base + ch] * gain;
            if (sample > 1.0f) sample = 1.0f;
            if (sample < -1.0f) sample = -1.0f;
            samples[base + ch] = sample;
        }

        if (metrics) {
            metrics->total_frames_processed++;
            metrics->frames_in_current_window++;
            if (metrics->frames_in_current_window == (UINT32)metrics->sample_rate) {
                float max_sample = metrics->max_sample_in_window;
                float max_db = max_sample > 0.0f ? 20.0f * log10f(max_sample) : -96.0f;
                double window_start = (double)metrics->windows_processed;
                double window_end = window_start + 1.0;
                limiter_metrics_log_window(metrics,
                                           window_start,
                                           window_end,
                                           max_db,
                                           metrics->threshold_crossings_in_window,
                                           FALSE);
                metrics->windows_processed++;
                metrics->frames_in_current_window = 0;
                metrics->max_sample_in_window = 0.0f;
                metrics->threshold_crossings_in_window = 0;
            }
        }
    }
}

static int parse_args(int argc, char **argv, AppConfig *config) {
    config->list_devices = 0;
    config->capture_index = -1;
    config->render_index = -1;
    config->limiter.threshold_db = -6.0f;
    config->limiter.attack_ms = 5.0f;
    config->limiter.release_ms = 50.0f;
    config->limiter.makeup_db = 0.0f;

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage();
            return 1;
        } else if (strcmp(arg, "--list-devices") == 0) {
            config->list_devices = 1;
        } else if (strcmp(arg, "--threshold") == 0 && i + 1 < argc) {
            config->limiter.threshold_db = (float)atof(argv[++i]);
        } else if (strcmp(arg, "--attack") == 0 && i + 1 < argc) {
            config->limiter.attack_ms = (float)atof(argv[++i]);
        } else if (strcmp(arg, "--release") == 0 && i + 1 < argc) {
            config->limiter.release_ms = (float)atof(argv[++i]);
        } else if (strcmp(arg, "--makeup") == 0 && i + 1 < argc) {
            config->limiter.makeup_db = (float)atof(argv[++i]);
        } else if (strcmp(arg, "--capture-index") == 0 && i + 1 < argc) {
            config->capture_index = atoi(argv[++i]);
        } else if (strcmp(arg, "--render-index") == 0 && i + 1 < argc) {
            config->render_index = atoi(argv[++i]);
        } else {
            fprintf(stderr, "Unknown argument: %s\n", arg);
            print_usage();
            return -1;
        }
    }

    return 0;
}

static void print_usage(void) {
    fprintf(stdout,
            "Usage: audio_limit [options]\n\n"
            "Options:\n"
            "  --list-devices            List active render endpoints and exit.\n"
            "  --threshold <dB>          Limiter threshold (default -6).\n"
            "  --attack <ms>             Attack time in milliseconds (default 5).\n"
            "  --release <ms>            Release time in milliseconds (default 50).\n"
            "  --makeup <dB>             Makeup gain in dB (default 0).\n"
            "  --capture-index <index>   Render endpoint index to monitor (loopback). Default is system render.\n"
            "  --render-index <index>    Render endpoint index to play limited audio. Default is system render.\n"
            "\n"
            "Typical routing: set your game to output to a virtual cable,\n"
            "run this limiter to capture the cable loopback, and render to\n"
            "your physical headset or speakers.\n");
}

static HRESULT list_render_devices(IMMDeviceEnumerator *enumerator) {
    IMMDeviceCollection *collection = NULL;
    HRESULT hr = IMMDeviceEnumerator_EnumAudioEndpoints(enumerator, eRender, DEVICE_STATE_ACTIVE, &collection);
    if (FAILED(hr)) {
        return hr;
    }

    UINT count = 0;
    hr = IMMDeviceCollection_GetCount(collection, &count);
    if (FAILED(hr)) {
        IMMDeviceCollection_Release(collection);
        return hr;
    }

    fprintf(stdout, "Render endpoints:\n");

    for (UINT i = 0; i < count; ++i) {
        IMMDevice *device = NULL;
        IPropertyStore *props = NULL;
        PROPVARIANT name;

        PropVariantInit(&name);

        hr = IMMDeviceCollection_Item(collection, i, &device);
        if (FAILED(hr)) {
            fprintf(stderr, "  [%u] <error retrieving device>\n", i);
            continue;
        }

        hr = IMMDevice_OpenPropertyStore(device, STGM_READ, &props);
        if (SUCCEEDED(hr)) {
            hr = IPropertyStore_GetValue(props, &PKEY_Device_FriendlyName, &name);
            if (SUCCEEDED(hr) && name.vt == VT_LPWSTR) {
                fprintf(stdout, "  [%u] %ls\n", i, name.pwszVal);
            } else {
                fprintf(stdout, "  [%u] <unknown name>\n", i);
            }
        }

        if (props) {
            IPropertyStore_Release(props);
        }
        PropVariantClear(&name);
        if (device) {
            IMMDevice_Release(device);
        }
    }

    IMMDeviceCollection_Release(collection);
    return S_OK;
}

static HRESULT get_device_by_index(IMMDeviceEnumerator *enumerator, EDataFlow flow, DWORD index, IMMDevice **device) {
    IMMDeviceCollection *collection = NULL;
    IMMDevice *result = NULL;
    HRESULT hr = IMMDeviceEnumerator_EnumAudioEndpoints(enumerator, flow, DEVICE_STATE_ACTIVE, &collection);
    if (FAILED(hr)) {
        return hr;
    }

    UINT count = 0;
    hr = IMMDeviceCollection_GetCount(collection, &count);
    if (FAILED(hr)) {
        IMMDeviceCollection_Release(collection);
        return hr;
    }

    if (index >= count) {
        IMMDeviceCollection_Release(collection);
        return E_INVALIDARG;
    }

    hr = IMMDeviceCollection_Item(collection, index, &result);
    IMMDeviceCollection_Release(collection);
    if (FAILED(hr)) {
        return hr;
    }

    *device = result;
    return S_OK;
}

static BOOL is_float_format(const WAVEFORMATEX *format) {
    if (format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        return TRUE;
    }
    if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)format;
        return IsEqualGUID(&ext->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    }
    return FALSE;
}

static BOOL is_pcm16_format(const WAVEFORMATEX *format) {
    if (format->wFormatTag == WAVE_FORMAT_PCM && format->wBitsPerSample == 16) {
        return TRUE;
    }
    if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)format;
        return ext->Format.wBitsPerSample == 16 && IsEqualGUID(&ext->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM);
    }
    return FALSE;
}

static void convert_to_float(const BYTE *input, float *output, UINT32 frames, UINT32 channels, const WAVEFORMATEX *format) {
    if (is_float_format(format)) {
        const float *src = (const float *)input;
        memcpy(output, src, sizeof(float) * frames * channels);
        return;
    }

    if (is_pcm16_format(format)) {
        const INT16 *src = (const INT16 *)input;
        for (UINT32 i = 0; i < frames * channels; ++i) {
            output[i] = (float)src[i] / 32768.0f;
        }
        return;
    }

    memset(output, 0, sizeof(float) * frames * channels);
}

static void convert_from_float(const float *input, BYTE *output, UINT32 frames, UINT32 channels, const WAVEFORMATEX *format) {
    if (is_float_format(format)) {
        float *dst = (float *)output;
        memcpy(dst, input, sizeof(float) * frames * channels);
        return;
    }

    if (is_pcm16_format(format)) {
        INT16 *dst = (INT16 *)output;
        for (UINT32 i = 0; i < frames * channels; ++i) {
            float sample = input[i];
            if (sample > 1.0f) sample = 1.0f;
            if (sample < -1.0f) sample = -1.0f;
            int value = (int)floorf(sample * 32767.0f + (sample >= 0.0f ? 0.5f : -0.5f));
            if (value > 32767) value = 32767;
            if (value < -32768) value = -32768;
            dst[i] = (INT16)value;
        }
        return;
    }

    memset(output, 0, frames * channels * (format->wBitsPerSample / 8));
}

static int run_pipeline(const AppConfig *config) {
    AudioPipeline pipeline;
    memset(&pipeline, 0, sizeof(pipeline));

    HRESULT hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&pipeline.enumerator);
    if (FAILED(hr)) {
        log_hresult("Failed to create MMDeviceEnumerator", hr);
        return 1;
    }

    if (config->capture_index >= 0) {
        hr = get_device_by_index(pipeline.enumerator, eRender, (DWORD)config->capture_index, &pipeline.capture_device);
        if (FAILED(hr)) {
            log_hresult("Failed to get capture (loopback) device", hr);
            goto cleanup;
        }
    } else {
        hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(pipeline.enumerator, eRender, eConsole, &pipeline.capture_device);
        if (FAILED(hr)) {
            log_hresult("Failed to get default render endpoint for loopback", hr);
            goto cleanup;
        }
    }

    if (config->render_index >= 0) {
        hr = get_device_by_index(pipeline.enumerator, eRender, (DWORD)config->render_index, &pipeline.render_device);
        if (FAILED(hr)) {
            log_hresult("Failed to get render device", hr);
            goto cleanup;
        }
    } else {
        hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(pipeline.enumerator, eRender, eConsole, &pipeline.render_device);
        if (FAILED(hr)) {
            log_hresult("Failed to get default render endpoint", hr);
            goto cleanup;
        }
    }

    hr = IMMDevice_Activate(pipeline.capture_device, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&pipeline.capture_client);
    if (FAILED(hr)) {
        log_hresult("Failed to activate capture client", hr);
        goto cleanup;
    }

    hr = IMMDevice_Activate(pipeline.render_device, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&pipeline.render_client);
    if (FAILED(hr)) {
        log_hresult("Failed to activate render client", hr);
        goto cleanup;
    }

    hr = IAudioClient_GetMixFormat(pipeline.capture_client, &pipeline.capture_format);
    if (FAILED(hr)) {
        log_hresult("Failed to get capture mix format", hr);
        goto cleanup;
    }

    hr = IAudioClient_GetMixFormat(pipeline.render_client, &pipeline.render_format);
    if (FAILED(hr)) {
        log_hresult("Failed to get render mix format", hr);
        goto cleanup;
    }

    REFERENCE_TIME hnsRequested = 0;
    hr = IAudioClient_Initialize(pipeline.capture_client,
                                 AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                 hnsRequested,
                                 0,
                                 pipeline.capture_format,
                                 NULL);
    if (FAILED(hr)) {
        log_hresult("Failed to initialize capture client", hr);
        goto cleanup;
    }

    hr = IAudioClient_Initialize(pipeline.render_client,
                                 AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                 hnsRequested,
                                 0,
                                 pipeline.capture_format,
                                 NULL);
    if (FAILED(hr)) {
        if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT) {
            fprintf(stderr, "Render device does not support the capture mix format, falling back to its default format.\n");
            hr = IAudioClient_Initialize(pipeline.render_client,
                                         AUDCLNT_SHAREMODE_SHARED,
                                         AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                         hnsRequested,
                                         0,
                                         pipeline.render_format,
                                         NULL);
            if (FAILED(hr)) {
                log_hresult("Failed to initialize render client", hr);
                goto cleanup;
            }
            pipeline.render_active_format = pipeline.render_format;
        } else {
            log_hresult("Failed to initialize render client", hr);
            goto cleanup;
        }
    } else {
        pipeline.render_active_format = pipeline.capture_format;
    }

    if (pipeline.render_active_format->nChannels != pipeline.capture_format->nChannels ||
        pipeline.render_active_format->nSamplesPerSec != pipeline.capture_format->nSamplesPerSec) {
        fprintf(stderr, "Capture and render devices must share channel count and sample rate.\n");
        goto cleanup;
    }

    hr = IAudioClient_GetService(pipeline.capture_client, &IID_IAudioCaptureClient, (void **)&pipeline.capture_reader);
    if (FAILED(hr)) {
        log_hresult("Failed to get capture service", hr);
        goto cleanup;
    }

    hr = IAudioClient_GetService(pipeline.render_client, &IID_IAudioRenderClient, (void **)&pipeline.render_writer);
    if (FAILED(hr)) {
        log_hresult("Failed to get render service", hr);
        goto cleanup;
    }

    hr = IAudioClient_GetBufferSize(pipeline.capture_client, &pipeline.capture_buffer_frames);
    if (FAILED(hr)) {
        log_hresult("Failed to get capture buffer size", hr);
        goto cleanup;
    }

    hr = IAudioClient_GetBufferSize(pipeline.render_client, &pipeline.render_buffer_frames);
    if (FAILED(hr)) {
        log_hresult("Failed to get render buffer size", hr);
        goto cleanup;
    }

    pipeline.capture_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    pipeline.render_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!pipeline.capture_event || !pipeline.render_event) {
        fprintf(stderr, "Failed to create event handles.\n");
        goto cleanup;
    }

    hr = IAudioClient_SetEventHandle(pipeline.capture_client, pipeline.capture_event);
    if (FAILED(hr)) {
        log_hresult("Failed to set capture event handle", hr);
        goto cleanup;
    }

    hr = IAudioClient_SetEventHandle(pipeline.render_client, pipeline.render_event);
    if (FAILED(hr)) {
        log_hresult("Failed to set render event handle", hr);
        goto cleanup;
    }

    float sample_rate = (float)pipeline.capture_format->nSamplesPerSec;
    limiter_prepare(&pipeline.limiter_state, &config->limiter, sample_rate);

    LogQueue *metrics_queue = NULL;
    if (log_queue_init(&pipeline.log_queue)) {
        pipeline.log_queue_initialized = TRUE;
        pipeline.log_thread = CreateThread(NULL, 0, log_thread_proc, &pipeline.log_queue, 0, NULL);
        if (pipeline.log_thread) {
            pipeline.log_thread_running = TRUE;
            metrics_queue = &pipeline.log_queue;
        } else {
            fprintf(stderr, "Failed to start log thread; logging will occur on the audio thread.\n");
            log_queue_destroy(&pipeline.log_queue);
            pipeline.log_queue_initialized = FALSE;
        }
    } else {
        fprintf(stderr, "Failed to initialize log queue; logging will occur on the audio thread.\n");
    }

    limiter_metrics_init(&pipeline.limiter_metrics, sample_rate, metrics_queue);

    HANDLE mmcss_handle = NULL;
    DWORD task_index = 0;
    mmcss_handle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);

    hr = IAudioClient_Start(pipeline.render_client);
    if (FAILED(hr)) {
        log_hresult("Failed to start render client", hr);
        goto cleanup;
    }

    hr = IAudioClient_Start(pipeline.capture_client);
    if (FAILED(hr)) {
        log_hresult("Failed to start capture client", hr);
        goto cleanup;
    }

    fprintf(stdout, "Limiter running. Press Ctrl+C to stop.\n");

    UINT32 float_buffer_capacity = pipeline.capture_buffer_frames * pipeline.capture_format->nChannels;
    float *float_buffer = (float *)malloc(sizeof(float) * float_buffer_capacity);
    if (!float_buffer) {
        fprintf(stderr, "Failed to allocate audio buffer.\n");
        goto cleanup;
    }

    HANDLE events[2] = { pipeline.capture_event, pipeline.render_event };

    while (!InterlockedCompareExchange(&g_should_stop, 0, 0)) {
        DWORD wait = WaitForMultipleObjects(2, events, FALSE, 2000);
        if (wait == WAIT_TIMEOUT) {
            fprintf(stderr, "Audio loop timeout.\n");
            break;
        }
        if (wait == WAIT_FAILED) {
            fprintf(stderr, "WaitForMultipleObjects failed: %lu\n", GetLastError());
            break;
        }

        UINT32 packet_frames = 0;
        while (SUCCEEDED(IAudioCaptureClient_GetNextPacketSize(pipeline.capture_reader, &packet_frames)) && packet_frames > 0) {
            BYTE *data = NULL;
            UINT32 frames_available = 0;
            DWORD flags = 0;

            hr = IAudioCaptureClient_GetBuffer(pipeline.capture_reader,
                                               &data,
                                               &frames_available,
                                               &flags,
                                               NULL,
                                               NULL);
            if (FAILED(hr)) {
                log_hresult("GetBuffer failed", hr);
                break;
            }

            if (frames_available * pipeline.capture_format->nChannels > float_buffer_capacity) {
                float_buffer_capacity = frames_available * pipeline.capture_format->nChannels;
                float *new_buffer = (float *)realloc(float_buffer, sizeof(float) * float_buffer_capacity);
                if (!new_buffer) {
                    fprintf(stderr, "Failed to grow audio buffer.\n");
                    IAudioCaptureClient_ReleaseBuffer(pipeline.capture_reader, frames_available);
                    goto loop_done;
                }
                float_buffer = new_buffer;
            }

            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                memset(float_buffer, 0, sizeof(float) * frames_available * pipeline.capture_format->nChannels);
            } else {
                convert_to_float(data, float_buffer, frames_available, pipeline.capture_format->nChannels, pipeline.capture_format);
            }

            IAudioCaptureClient_ReleaseBuffer(pipeline.capture_reader, frames_available);

            limiter_process_buffer(&pipeline.limiter_state,
                                   &pipeline.limiter_metrics,
                                   float_buffer,
                                   frames_available,
                                   pipeline.capture_format->nChannels);

            UINT32 frames_remaining = frames_available;
            UINT32 frame_offset = 0;

            while (frames_remaining > 0) {
                UINT32 padding = 0;
                hr = IAudioClient_GetCurrentPadding(pipeline.render_client, &padding);
                if (FAILED(hr)) {
                    log_hresult("GetCurrentPadding failed", hr);
                    goto loop_done;
                }

                UINT32 frames_free = pipeline.render_buffer_frames - padding;
                if (frames_free == 0) {
                    WaitForSingleObject(pipeline.render_event, 10);
                    continue;
                }

                UINT32 frames_to_write = frames_remaining < frames_free ? frames_remaining : frames_free;
                BYTE *render_data = NULL;

                hr = IAudioRenderClient_GetBuffer(pipeline.render_writer, frames_to_write, &render_data);
                if (FAILED(hr)) {
                    log_hresult("GetBuffer (render) failed", hr);
                    goto loop_done;
                }

                convert_from_float(float_buffer + frame_offset * pipeline.capture_format->nChannels,
                                   render_data,
                                   frames_to_write,
                                   pipeline.capture_format->nChannels,
                                   pipeline.render_active_format);

                hr = IAudioRenderClient_ReleaseBuffer(pipeline.render_writer, frames_to_write, 0);
                if (FAILED(hr)) {
                    log_hresult("ReleaseBuffer (render) failed", hr);
                    goto loop_done;
                }

                frames_remaining -= frames_to_write;
                frame_offset += frames_to_write;
            }
        }
    }

loop_done:
    if (pipeline.limiter_metrics.frames_in_current_window > 0 && pipeline.limiter_metrics.sample_rate > 0.0) {
        float max_sample = pipeline.limiter_metrics.max_sample_in_window;
        float max_db = max_sample > 0.0f ? 20.0f * log10f(max_sample) : -96.0f;
        double window_start = (double)pipeline.limiter_metrics.windows_processed;
        double window_end = window_start + ((double)pipeline.limiter_metrics.frames_in_current_window / pipeline.limiter_metrics.sample_rate);
        limiter_metrics_log_window(&pipeline.limiter_metrics,
                                   window_start,
                                   window_end,
                                   max_db,
                                   pipeline.limiter_metrics.threshold_crossings_in_window,
                                   TRUE);
    }

    if (float_buffer) {
        free(float_buffer);
    }

cleanup:
    InterlockedExchange(&g_should_stop, 1);

    if (pipeline.log_queue_initialized && pipeline.log_queue.event) {
        SetEvent(pipeline.log_queue.event);
    }

    if (pipeline.capture_client) {
        IAudioClient_Stop(pipeline.capture_client);
    }
    if (pipeline.render_client) {
        IAudioClient_Stop(pipeline.render_client);
    }

    if (pipeline.capture_event) CloseHandle(pipeline.capture_event);
    if (pipeline.render_event) CloseHandle(pipeline.render_event);

    if (mmcss_handle) {
        AvRevertMmThreadCharacteristics(mmcss_handle);
    }

    if (pipeline.log_thread_running && pipeline.log_thread) {
        WaitForSingleObject(pipeline.log_thread, 2000);
        CloseHandle(pipeline.log_thread);
        pipeline.log_thread = NULL;
        pipeline.log_thread_running = FALSE;
    }

    if (pipeline.log_queue_initialized) {
        log_queue_destroy(&pipeline.log_queue);
        pipeline.log_queue_initialized = FALSE;
    }

    if (pipeline.capture_reader) IAudioCaptureClient_Release(pipeline.capture_reader);
    if (pipeline.render_writer) IAudioRenderClient_Release(pipeline.render_writer);
    if (pipeline.capture_client) IAudioClient_Release(pipeline.capture_client);
    if (pipeline.render_client) IAudioClient_Release(pipeline.render_client);
    if (pipeline.capture_device) IMMDevice_Release(pipeline.capture_device);
    if (pipeline.render_device) IMMDevice_Release(pipeline.render_device);
    if (pipeline.enumerator) IMMDeviceEnumerator_Release(pipeline.enumerator);
    if (pipeline.capture_format) CoTaskMemFree(pipeline.capture_format);
    if (pipeline.render_format) CoTaskMemFree(pipeline.render_format);

    return 0;
}

int main(int argc, char **argv) {
    AppConfig config;
    int parse_result = parse_args(argc, argv, &config);
    if (parse_result != 0) {
        return parse_result > 0 ? 0 : 1;
    }

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        log_hresult("CoInitializeEx failed", hr);
        return 1;
    }

    IMMDeviceEnumerator *enumerator = NULL;
    hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&enumerator);
    if (FAILED(hr)) {
        log_hresult("Failed to create enumerator for listing", hr);
        CoUninitialize();
        return 1;
    }

    if (config.list_devices) {
        HRESULT list_hr = list_render_devices(enumerator);
        if (FAILED(list_hr)) {
            log_hresult("Failed to list devices", list_hr);
        }
        IMMDeviceEnumerator_Release(enumerator);
        CoUninitialize();
        return FAILED(list_hr) ? 1 : 0;
    }

    IMMDeviceEnumerator_Release(enumerator);

    if (!SetConsoleCtrlHandler(console_ctrl_handler, TRUE)) {
        fprintf(stderr, "Failed to register console control handler.\n");
        CoUninitialize();
        return 1;
    }

    int result = run_pipeline(&config);

    CoUninitialize();
    return result;
}

