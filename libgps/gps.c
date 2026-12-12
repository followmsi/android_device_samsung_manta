/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * GPS HAL wrapper for manta.
 *
 * The prebuilt BCM4752 HAL and daemon count GPS weeks modulo 1024 and have
 * reported dates 1024 weeks in the past since the rollover of 6 April 2019:
 * positions are right, but every fix and NMEA sentence is dated 1999-2019.
 * This module loads the prebuilt HAL and adds the missing 1024 weeks to
 * location timestamps and to the dates in RMC and ZDA sentences before
 * passing them on.
 *
 * The prebuilt daemon also aborts if a session is started while one is
 * already running, which Android 10 does: it calls start() again when the HAL
 * reports its capabilities. The wrapper forwards start() only when stopped.
 *
 * Everything else is forwarded unchanged.
 */

#define LOG_TAG "gps.manta"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <cutils/log.h>
#include <hardware/gps.h>
#include <hardware/hardware.h>

#ifndef GPS_VENDOR_LIB
#define GPS_VENDOR_LIB "/system/lib/hw/gps.manta.vendor.so"
#endif

/* Start of GPS week 2048, the second rollover: 2019-04-07T00:00:00Z */
#define GPS_WEEK_ROLLOVER_MS 1554595200000LL
/* 1024 weeks */
#define GPS_WEEK_ROLLOVER_OFFSET_MS 619315200000LL
#define GPS_WEEK_ROLLOVER_OFFSET_S (GPS_WEEK_ROLLOVER_OFFSET_MS / 1000)

/* NMEA allows 82 characters; the prebuilt daemon's $PGLOR sentences reach about 210 */
#define NMEA_MAX_LENGTH 256

static const GpsInterface *vendor_interface;
static hw_device_t *vendor_device;
static GpsCallbacks *client_callbacks;
static GpsCallbacks wrapped_callbacks;
static GpsInterface wrapped_interface;
static bool rollover_logged;

static pthread_mutex_t session_lock = PTHREAD_MUTEX_INITIALIZER;
static bool session_started;

static void log_rollover_once(void)
{
    if (!rollover_logged) {
        rollover_logged = true;
        ALOGI("GPS week rollover: adding 1024 weeks to reported dates");
    }
}

static GpsUtcTime fix_timestamp(GpsUtcTime timestamp)
{
    if (timestamp > 0 && timestamp < GPS_WEEK_ROLLOVER_MS) {
        log_rollover_once();
        return timestamp + GPS_WEEK_ROLLOVER_OFFSET_MS;
    }
    return timestamp;
}

/*
 * Moves a date forward by 1024 weeks if it lies before the rollover.
 * Returns true if the date was changed.
 */
static bool fix_date(int *day, int *month, int *year)
{
    struct tm tm;
    time_t t;

    memset(&tm, 0, sizeof(tm));
    tm.tm_mday = *day;
    tm.tm_mon = *month - 1;
    tm.tm_year = *year - 1900;
    t = timegm(&tm);
    if (t == (time_t) -1 || (long long) t * 1000 >= GPS_WEEK_ROLLOVER_MS)
        return false;

    t += GPS_WEEK_ROLLOVER_OFFSET_S;
    gmtime_r(&t, &tm);
    *day = tm.tm_mday;
    *month = tm.tm_mon + 1;
    *year = tm.tm_year + 1900;
    log_rollover_once();
    return true;
}

/*
 * Rewrites the date in an RMC or ZDA sentence and its checksum.
 * Returns the new length, or 0 if the sentence was left alone.
 */
static int fix_nmea(char *out, size_t out_size, const char *in, int length)
{
    char *fields[24];
    char buf[NMEA_MAX_LENGTH];
    char date[16];
    char *p, *star;
    int count = 0, day, month, year, field, i, n;
    unsigned char sum = 0;

    if (length <= 7 || length >= (int) sizeof(buf) || in[0] != '$')
        return 0;
    if (strncmp(in + 3, "RMC,", 4) && strncmp(in + 3, "ZDA,", 4))
        return 0;

    memcpy(buf, in, length);
    buf[length] = '\0';
    star = strchr(buf, '*');
    if (star == NULL)
        return 0;
    *star = '\0';

    for (p = buf; p != NULL && count < 24; count++) {
        fields[count] = p;
        p = strchr(p, ',');
        if (p != NULL)
            *p++ = '\0';
    }

    if (!strncmp(in + 3, "RMC", 3)) {
        /* $xxRMC,time,status,lat,N,lon,E,speed,course,ddmmyy,... */
        field = 9;
        if (count <= field || sscanf(fields[field], "%2d%2d%2d", &day, &month, &year) != 3)
            return 0;
        year += year < 80 ? 2000 : 1900;
        if (!fix_date(&day, &month, &year))
            return 0;
        snprintf(date, sizeof(date), "%02d%02d%02d", day, month, year % 100);
        fields[field] = date;
    } else {
        /* $xxZDA,time,dd,mm,yyyy,zone_h,zone_m */
        if (count <= 4 || sscanf(fields[2], "%d", &day) != 1 ||
                sscanf(fields[3], "%d", &month) != 1 || sscanf(fields[4], "%d", &year) != 1)
            return 0;
        if (!fix_date(&day, &month, &year))
            return 0;
        snprintf(date, sizeof(date), "%02d,%02d,%04d", day, month, year);
        fields[2] = date;
        count = 3 + (count - 5);
        memmove(&fields[3], &fields[5], (count - 3) * sizeof(fields[0]));
    }

    n = 0;
    for (i = 0; i < count; i++) {
        n += snprintf(out + n, out_size - n, "%s%s", i ? "," : "", fields[i]);
        if (n >= (int) out_size)
            return 0;
    }
    for (i = 1; i < n; i++)
        sum ^= (unsigned char) out[i];
    n += snprintf(out + n, out_size - n, "*%02X\r\n", sum);
    if (n >= (int) out_size)
        return 0;
    return n;
}

static void location_cb(GpsLocation *location)
{
    GpsLocation fixed;

    if (location == NULL) {
        client_callbacks->location_cb(location);
        return;
    }
    fixed = *location;
    fixed.timestamp = fix_timestamp(location->timestamp);
    client_callbacks->location_cb(&fixed);
}

static void nmea_cb(GpsUtcTime timestamp, const char *nmea, int length)
{
    char fixed[NMEA_MAX_LENGTH];
    int fixed_length;

    /*
     * The prebuilt HAL sometimes reports a sentence with no data or with a
     * length that does not end at its terminator. The GNSS HIDL wrapper aborts
     * unless nmea[length] is '\0', so drop the first kind and pass a
     * terminated copy of everything else.
     */
    if (nmea == NULL || length <= 0)
        return;

    fixed_length = fix_nmea(fixed, sizeof(fixed), nmea, length);
    if (fixed_length == 0) {
        fixed_length = strnlen(nmea, length);
        if (fixed_length == 0)
            return;
        if (fixed_length >= (int) sizeof(fixed))
            fixed_length = sizeof(fixed) - 1;
        memcpy(fixed, nmea, fixed_length);
        fixed[fixed_length] = '\0';
    }
    client_callbacks->nmea_cb(fix_timestamp(timestamp), fixed, fixed_length);
}

static int wrapper_init(GpsCallbacks *callbacks)
{
    /* The client keeps its callbacks alive, as the HAL interface requires. */
    client_callbacks = callbacks;
    wrapped_callbacks = *callbacks;
    wrapped_callbacks.location_cb = location_cb;
    wrapped_callbacks.nmea_cb = nmea_cb;
    return vendor_interface->init(&wrapped_callbacks);
}

static int wrapper_start(void)
{
    int ret = 0;

    pthread_mutex_lock(&session_lock);
    if (session_started) {
        ALOGD("%s: session already started", __func__);
    } else {
        ret = vendor_interface->start();
        session_started = ret == 0;
    }
    pthread_mutex_unlock(&session_lock);
    return ret;
}

static int wrapper_stop(void)
{
    int ret;

    pthread_mutex_lock(&session_lock);
    ret = vendor_interface->stop();
    session_started = false;
    pthread_mutex_unlock(&session_lock);
    return ret;
}

static void wrapper_cleanup(void)
{
    pthread_mutex_lock(&session_lock);
    vendor_interface->cleanup();
    session_started = false;
    pthread_mutex_unlock(&session_lock);
}

static const GpsInterface *wrapper_get_gps_interface(struct gps_device_t *dev __unused)
{
    return &wrapped_interface;
}

static int wrapper_close(hw_device_t *device)
{
    if (vendor_device != NULL && vendor_device->close != NULL)
        vendor_device->close(vendor_device);
    vendor_device = NULL;
    free(device);
    return 0;
}

static int wrapper_open(const hw_module_t *module, const char *id, hw_device_t **device)
{
    hw_module_t *vendor_module;
    struct gps_device_t *gps_device;
    void *handle;
    int ret;

    handle = dlopen(GPS_VENDOR_LIB, RTLD_NOW);
    if (handle == NULL) {
        ALOGE("%s: cannot load %s: %s", __func__, GPS_VENDOR_LIB, dlerror());
        return -EINVAL;
    }
    vendor_module = (hw_module_t *) dlsym(handle, HAL_MODULE_INFO_SYM_AS_STR);
    if (vendor_module == NULL) {
        ALOGE("%s: no module in %s", __func__, GPS_VENDOR_LIB);
        return -EINVAL;
    }

    ret = vendor_module->methods->open(vendor_module, id, &vendor_device);
    if (ret != 0 || vendor_device == NULL) {
        ALOGE("%s: vendor open failed: %d", __func__, ret);
        return ret != 0 ? ret : -EINVAL;
    }
    vendor_interface = ((struct gps_device_t *) vendor_device)->get_gps_interface(
            (struct gps_device_t *) vendor_device);
    if (vendor_interface == NULL) {
        ALOGE("%s: vendor HAL returned no interface", __func__);
        return -EINVAL;
    }

    wrapped_interface = *vendor_interface;
    wrapped_interface.init = wrapper_init;
    wrapped_interface.start = wrapper_start;
    wrapped_interface.stop = wrapper_stop;
    wrapped_interface.cleanup = wrapper_cleanup;

    gps_device = calloc(1, sizeof(*gps_device));
    if (gps_device == NULL)
        return -ENOMEM;
    gps_device->common.tag = HARDWARE_DEVICE_TAG;
    gps_device->common.version = 0;
    gps_device->common.module = (hw_module_t *) module;
    gps_device->common.close = wrapper_close;
    gps_device->get_gps_interface = wrapper_get_gps_interface;
    *device = &gps_device->common;
    return 0;
}

static struct hw_module_methods_t gps_module_methods = {
    .open = wrapper_open,
};

struct hw_module_t HAL_MODULE_INFO_SYM = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = 1,
    .hal_api_version = 0,
    .id = GPS_HARDWARE_MODULE_ID,
    .name = "manta GPS HAL wrapper",
    .author = "The LineageOS Project",
    .methods = &gps_module_methods,
};
