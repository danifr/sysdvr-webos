/*
 * NDL DirectMedia API 1 backend for webOS 3.5 - 4.x.
 *
 * libNDL_directmedia.so.1 on webOS 4 keeps the SONAME of the webOS 5 library
 * but exposes the older API: separate DirectVideo / DirectAudio sinks with no
 * shared Load/Unload timeline and no PTS on feed calls.
 */
#include "sysdvr/ndl_media.h"
#include "sysdvr/log.h"

#include <NDL_directmedia.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct ndl_media {
    bool initialized;
    bool video_open;
    bool audio_open;
    pthread_mutex_t feed_lock;
};

static void resource_released(const char *type)
{
    LOGF("[ndl4] resource released: %s\n", type ? type : "?");
}

static void read_machine_name(char *name, size_t size)
{
    name[0] = '\0';
    FILE *f = fopen("/etc/prefs/properties/machineName", "r");
    if (!f) {
        return;
    }
    size_t n = fread(name, 1, size - 1, f);
    fclose(f);
    name[n] = '\0';
    name[strcspn(name, "\r\n")] = '\0';
}

/* On Realtek k3lp/k5lp the developer-mode jail omits /dev/rtkmem, and the
 * first DirectVideoPlay then segfaults inside libkadaptor (new_flow). */
static bool realtek_jail_broken(const char *machine)
{
    if (strncmp(machine, "k3lp", 4) != 0 && strncmp(machine, "k5lp", 4) != 0) {
        return false;
    }
    return access("/dev/rtkmem", R_OK) != 0;
}

ndl_media *ndl_media_create(const char *app_id)
{
    ndl_media *p = calloc(1, sizeof(*p));
    if (!p) {
        return NULL;
    }
    if (pthread_mutex_init(&p->feed_lock, NULL) != 0) {
        free(p);
        return NULL;
    }

    char machine[32];
    read_machine_name(machine, sizeof(machine));
    LOGF("[ndl4] machine=%s rtkmem=%s\n", machine,
         access("/dev/rtkmem", R_OK) == 0 ? "ok" : "missing");
    if (realtek_jail_broken(machine)) {
        LOGF("[ndl4] /dev/rtkmem missing in app jail; NDL video unusable on %s\n", machine);
        pthread_mutex_destroy(&p->feed_lock);
        free(p);
        return NULL;
    }

    if (NDL_DirectMediaInit(app_id, resource_released) != 0) {
        LOGF("[ndl4] init failed: %s\n", NDL_DirectMediaGetError());
        pthread_mutex_destroy(&p->feed_lock);
        free(p);
        return NULL;
    }

    p->initialized = true;
    LOGF("[ndl4] DirectMedia v1 initialized as %s\n", app_id);
    return p;
}

static void fit_video(int ew, int eh, int dw, int dh)
{
    int w = dw;
    int h = dw * eh / ew;
    if (h > dh) {
        h = dh;
        w = dh * ew / eh;
    }
    int x = (dw - w) / 2;
    int y = (dh - h) / 2;
    if (NDL_DirectVideoSetArea(x, y, w, h) != 0) {
        LOGF("[ndl4] set-area warning: %s\n", NDL_DirectMediaGetError());
    }
    LOGF("[ndl4] video area %d,%d %dx%d\n", x, y, w, h);
}

static bool open_video(ndl_media *p, int ew, int eh, int dw, int dh)
{
    NDL_DIRECTVIDEO_DATA_INFO_T info = {
        .width = ew,
        .height = eh,
        .source = NDL_DIRECTVIDEO_SRC_TYPE_H264,
    };
    LOGF("[ndl4] opening H264 %dx%d\n", ew, eh);
    if (NDL_DirectVideoOpen(&info) != 0) {
        LOGF("[ndl4] video open failed: %s\n", NDL_DirectMediaGetError());
        return false;
    }
    p->video_open = true;
    fit_video(ew, eh, dw, dh);
    return true;
}

static bool open_audio(ndl_media *p, int sample_rate, int channels)
{
    NDL_DIRECTAUDIO_DATA_INFO_T info = {
        .number_of_channel = (unsigned int)channels,
        .bit_per_sample = 16,
        .no_delay_mode = NDL_DIRECTAUDIO_NODELAY_MODE_DEFAULT,
        .channel = NDL_DIRECTAUDIO_CH_MAIN,
        .source = NDL_DIRECTAUDIO_SRC_TYPE_PCM,
        .frequency = NDL_DIRECTAUDIO_SAMPLING_FREQ_OF(sample_rate),
    };
    LOGF("[ndl4] opening PCM S16LE %dch %dHz\n", channels, sample_rate);
    if (NDL_DirectAudioOpen(&info) != 0) {
        LOGF("[ndl4] audio open failed: %s\n", NDL_DirectMediaGetError());
        return false;
    }
    p->audio_open = true;
    return true;
}

bool ndl_media_open(
    ndl_media *p,
    int ew,
    int eh,
    int sample_rate,
    int channels,
    int dw,
    int dh)
{
    if (!p || !p->initialized) {
        return false;
    }
    return open_video(p, ew, eh, dw, dh) && open_audio(p, sample_rate, channels);
}

bool ndl_media_open_video_only(
    ndl_media *p,
    int ew,
    int eh,
    int dw,
    int dh)
{
    if (!p || !p->initialized) {
        return false;
    }
    return open_video(p, ew, eh, dw, dh);
}

ndl_feed_result ndl_media_feed_video(
    ndl_media *p,
    const void *data,
    size_t size,
    uint64_t pts_us)
{
    (void)pts_us;
    if (!p || !p->video_open || !data || size == 0) {
        return NDL_FEED_ERROR;
    }
    pthread_mutex_lock(&p->feed_lock);
    int rc = NDL_DirectVideoPlay((void *)data, (unsigned int)size);
    pthread_mutex_unlock(&p->feed_lock);
    return rc == 0 ? NDL_FEED_OK : NDL_FEED_RETRY;
}

ndl_feed_result ndl_media_feed_audio(
    ndl_media *p,
    const void *data,
    size_t size,
    uint64_t pts_us)
{
    (void)pts_us;
    if (!p || !p->audio_open || !data || size == 0) {
        return NDL_FEED_ERROR;
    }
    pthread_mutex_lock(&p->feed_lock);
    int rc = NDL_DirectAudioPlay((void *)data, (unsigned int)size);
    pthread_mutex_unlock(&p->feed_lock);
    return rc == 0 ? NDL_FEED_OK : NDL_FEED_RETRY;
}

void ndl_media_destroy(ndl_media *p)
{
    if (!p) {
        return;
    }
    if (p->video_open) {
        NDL_DirectVideoClose();
    }
    if (p->audio_open) {
        NDL_DirectAudioClose();
    }
    if (p->initialized) {
        NDL_DirectMediaQuit();
    }
    pthread_mutex_destroy(&p->feed_lock);
    free(p);
}
