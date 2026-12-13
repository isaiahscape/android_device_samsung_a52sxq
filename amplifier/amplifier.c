/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "audio_amplifier_tas256x"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cutils/properties.h>
#include <hardware/audio_amplifier.h>
#include <hardware/hardware.h>
#include <log/log.h>
#include <tinyalsa/asoundlib.h>

#include "audio_hw.h"
#include "platform.h"
#include "platform_api.h"

#define TAS_SMARTAMP_DISABLE_PROP "persist.vendor.audio.tas256x.smartamp.disable"

#define CAL_BUF_SIZE 32

struct tas256x_device {
    amplifier_device_t amp_dev;
    struct audio_device* adev;
    bool speaker_active[SND_DEVICE_OUT_END];
    struct audio_usecase* vi_usecase;
    struct pcm* vi_pcm;
};

/* Same configuration as pcm_config_sa in the stock HAL */
static struct pcm_config pcm_config_sa = {
        .channels = 2,
        .rate = 48000,
        .period_size = 256,
        .period_count = 4,
        .format = PCM_FORMAT_S16_LE,
        .start_threshold = 0,
        .stop_threshold = 0,
        .avail_min = 0,
};

static const struct {
    const char* efs;
    const char* sysfs;
} kCalibrationPaths[] = {
        {"/efs/tas25xx/calib_re", "/sys/class/tas25xx/calib/rdc"},
        {"/efs/tas25xx/amb_temp", "/sys/class/tas25xx/calib/temp"},
        {"/efs/tas25xx/calib_re_r", "/sys/class/tas25xx/calib/rdc_r"},
        {"/efs/tas25xx/amb_temp_r", "/sys/class/tas25xx/calib/temp_r"},
};

static void restore_calibration(void) {
    for (size_t i = 0; i < sizeof(kCalibrationPaths) / sizeof(kCalibrationPaths[0]); i++) {
        const char* efs = kCalibrationPaths[i].efs;
        const char* sysfs = kCalibrationPaths[i].sysfs;
        char buf[CAL_BUF_SIZE] = {0};

        int fd = open(efs, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            ALOGW("%s: failed to open %s: %s", __func__, efs, strerror(errno));
            continue;
        }
        ssize_t len = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (len <= 0) {
            ALOGW("%s: failed to read %s", __func__, efs);
            continue;
        }

        if (!strncmp(buf, "-1", 2)) {
            ALOGD("%s: %s is not calibrated, skipping", __func__, efs);
            continue;
        }

        fd = open(sysfs, O_WRONLY | O_CLOEXEC);
        if (fd < 0) {
            ALOGE("%s: failed to open %s: %s", __func__, sysfs, strerror(errno));
            continue;
        }
        if (write(fd, buf, strlen(buf)) < 0) {
            ALOGE("%s: failed to write %s: %s", __func__, sysfs, strerror(errno));
        } else {
            ALOGD("%s: wrote %s from %s to %s", __func__, buf, efs, sysfs);
        }
        close(fd);
    }
}

static bool is_feedback_snd_device(struct audio_device* adev, snd_device_t snd_device) {
    char name[DEVICE_NAME_MAX_SIZE] = {0};

    if (snd_device <= SND_DEVICE_NONE || snd_device >= SND_DEVICE_OUT_END) return false;

    if (platform_get_snd_device_name_extn(adev->platform, snd_device, name) < 0) return false;

    /* Speaker-protected devices are handled by QTI speaker protection */
    return strstr(name, "speaker") != NULL && strstr(name, "protected") == NULL;
}

static bool any_speaker_active(struct tas256x_device* tas) {
    for (int i = 0; i < SND_DEVICE_OUT_END; i++) {
        if (tas->speaker_active[i]) return true;
    }
    return false;
}

static void disable_vi_feedback(struct tas256x_device* tas) {
    struct audio_device* adev = tas->adev;

    if (tas->vi_pcm) {
        pcm_close(tas->vi_pcm);
        tas->vi_pcm = NULL;
    }

    if (tas->vi_usecase) {
        ALOGV("%s: disabling USECASE_AUDIO_SPKR_CALIB_TX", __func__);
        disable_audio_route(adev, tas->vi_usecase);
        disable_snd_device(adev, SND_DEVICE_IN_CAPTURE_VI_FEEDBACK);
        list_remove(&tas->vi_usecase->list);
        free(tas->vi_usecase);
        tas->vi_usecase = NULL;
        ALOGD("%s: feedback disabled", __func__);
    }
}

static int enable_vi_feedback(struct tas256x_device* tas) {
    struct audio_device* adev = tas->adev;
    struct audio_usecase* uc;
    int pcm_id, ret = 0;

    if (tas->vi_usecase) return 0;

    uc = (struct audio_usecase*)calloc(1, sizeof(struct audio_usecase));
    if (!uc) return -ENOMEM;

    uc->id = USECASE_AUDIO_SPKR_CALIB_TX;
    uc->type = PCM_CAPTURE;
    uc->in_snd_device = SND_DEVICE_IN_CAPTURE_VI_FEEDBACK;
    uc->out_snd_device = SND_DEVICE_NONE;
    list_init(&uc->device_list);
    list_add_tail(&adev->usecase_list, &uc->list);
    tas->vi_usecase = uc;

    ALOGV("%s: enabling SND_DEVICE_IN_CAPTURE_VI_FEEDBACK", __func__);
    enable_snd_device(adev, SND_DEVICE_IN_CAPTURE_VI_FEEDBACK);
    ALOGV("%s: enabling USECASE_AUDIO_SPKR_CALIB_TX", __func__);
    enable_audio_route(adev, uc);

    pcm_id = platform_get_pcm_device_id(uc->id, PCM_CAPTURE);
    if (pcm_id < 0) {
        ALOGE("%s: invalid USECASE_AUDIO_SPKR_CALIB_TX pcm device id %d", __func__, pcm_id);
        ret = -ENODEV;
        goto error;
    }

    ALOGV("%s: using PCM device %d", __func__, pcm_id);
    tas->vi_pcm = pcm_open(adev->snd_card, pcm_id, PCM_IN, &pcm_config_sa);
    if (!tas->vi_pcm || !pcm_is_ready(tas->vi_pcm)) {
        ALOGE("%s: unable to open PCM device %d: %s", __func__, pcm_id,
              tas->vi_pcm ? pcm_get_error(tas->vi_pcm) : "no memory");
        ret = -EIO;
        goto error;
    }

    if (pcm_start(tas->vi_pcm) < 0) {
        ALOGE("%s: PCM start failed: %s", __func__, pcm_get_error(tas->vi_pcm));
        ret = -EIO;
        goto error;
    }

    ALOGD("%s: feedback enabled", __func__);
    return 0;

error:
    disable_vi_feedback(tas);
    return ret;
}

static int amp_calibrate(amplifier_device_t* device, void* adev) {
    struct tas256x_device* tas = (struct tas256x_device*)device;

    tas->adev = (struct audio_device*)adev;
    restore_calibration();

    return 0;
}

static int amp_enable_output_devices(amplifier_device_t* device, uint32_t devices, bool enable) {
    struct tas256x_device* tas = (struct tas256x_device*)device;
    snd_device_t snd_device = (snd_device_t)devices;

    if (!tas->adev || !is_feedback_snd_device(tas->adev, snd_device)) return 0;

    tas->speaker_active[snd_device] = enable;

    if (enable) {
        if (property_get_bool(TAS_SMARTAMP_DISABLE_PROP, false)) {
            ALOGW("%s: SmartAmp protection is disabled through property", __func__);
            return 0;
        }
        return enable_vi_feedback(tas);
    }

    if (!any_speaker_active(tas)) disable_vi_feedback(tas);

    return 0;
}

static int amp_dev_close(hw_device_t* device) {
    struct tas256x_device* tas = (struct tas256x_device*)device;

    if (tas->adev) disable_vi_feedback(tas);
    free(tas);

    return 0;
}

static int amp_module_open(const hw_module_t* module, const char* name, hw_device_t** device) {
    struct tas256x_device* tas;

    if (strcmp(name, AMPLIFIER_HARDWARE_INTERFACE)) {
        ALOGE("%s: %s does not match amplifier hardware interface name", __func__, name);
        return -ENODEV;
    }

    tas = (struct tas256x_device*)calloc(1, sizeof(struct tas256x_device));
    if (!tas) return -ENOMEM;

    tas->amp_dev.common.tag = HARDWARE_DEVICE_TAG;
    tas->amp_dev.common.module = (hw_module_t*)module;
    tas->amp_dev.common.version = AMPLIFIER_DEVICE_API_VERSION_CURRENT;
    tas->amp_dev.common.close = amp_dev_close;

    tas->amp_dev.calibrate = amp_calibrate;
    tas->amp_dev.enable_output_devices = amp_enable_output_devices;

    *device = (hw_device_t*)tas;

    return 0;
}

static struct hw_module_methods_t hal_module_methods = {
        .open = amp_module_open,
};

amplifier_module_t HAL_MODULE_INFO_SYM = {
        .common =
                {
                        .tag = HARDWARE_MODULE_TAG,
                        .module_api_version = AMPLIFIER_MODULE_API_VERSION_0_1,
                        .hal_api_version = HARDWARE_HAL_API_VERSION,
                        .id = AMPLIFIER_HARDWARE_MODULE_ID,
                        .name = "TAS256x audio amplifier HAL",
                        .author = "The LineageOS Project",
                        .methods = &hal_module_methods,
                },
};
