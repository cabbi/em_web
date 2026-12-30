#ifndef __EM_TIME_H
#define __EM_TIME_H   

#include "em_defs.h"

#ifdef EM_TIME

#include <time.h>
#include <sys/time.h>
#include <esp_timer.h>
#include <esp_sntp.h>

#include "em_log.h"
#include "em_epoch.h"
#include "em_timeout.h"
#include "em_threading.h"
#include "em_duration.h"
#include "em_wifi.h"

// EmTime class for handling time-related operations.
// Class has only static methods since it cannot have multiple instances.
class EmTime {
public:
    // Begins the time management by configuring the NTP server and time zone
    // waiting for a timeout. Call this method if you are connected to WiFi.  
    static bool begin(const EmDuration& initTimeout,
                      const char* tz = nullptr,
                      const char* ntpServer1 = "pool.ntp.org",
                      const char* ntpServer2 = "time.nist.gov",
                      const char* ntpServer3 = nullptr);

    // Begins the time management by configuring the NTP server and time zone
    // waiting for EmWiFi callback once connected to the internet.  
    static bool begin(const char* tz = nullptr,
                      const char* ntpServer1 = "pool.ntp.org",
                      const char* ntpServer2 = "time.nist.gov",
                      const char* ntpServer3 = nullptr);

    static bool isStarted() {
        return s_isStarted.load();
    }

    static bool isInitialized() {
        return s_isInitialized.load();
    }

    // Takes the system clock as valid without waiting for the NTP sync, if it holds a
    // plausible date. The RTC keeps the time across software, watchdog and panic restarts
    // (NOT across power cycles), so a restart while offline does not lose the time.
    // NOTE: it can be called before 'begin'. Returns true if the time is (now) initialized.
    static bool adoptSystemTime() {
        if (isInitialized()) {
            return true;
        }
        time_t now = time(nullptr);
        struct tm t;
        gmtime_r(&now, &t);
        if (t.tm_year <= 120) { // Same valid year check as the NTP sync callback
            return false;
        }
        logInfo<100>("EmTime", "Time kept from before the restart: %d-%02d-%02d %02d:%02d:%02d (UTC)",
                      t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                      t.tm_hour, t.tm_min, t.tm_sec);
        s_isInitialized.store(true);
        return true;
    }

    static void setTimeZone(const char* tz) {
        setenv("TZ", tz == nullptr ? "" : tz , 1);
        tzset();
    }

    // Get the current utc time in seconds since epoch
    template<typename T>
    static bool nowUtc(EmEpochBase<T>& currentTime) {
        if (isInitialized()) {
            currentTime.value = static_cast<T>(time(nullptr));
            return true;
        }
        return false;
    }

    // Get the current utc time in milliseconds since epoch
    static bool nowUtcMs(EmEpochAsMillisec& currentTimeMs) {
        if (isInitialized()) {
            struct timeval tv;
            gettimeofday(&tv, nullptr);
            currentTimeMs = EmEpochAsMillisec(static_cast<int64_t>(tv.tv_sec) * 1000 + tv.tv_usec / 1000);
            return true;
        }
        return false;
    }

    // Get the current local time in seconds since 1970-01-01 00:00 "local wall clock",
    // i.e. UTC epoch + timezone offset (DST included).
    // NOTE: this is NOT a UTC epoch: do not compare it with UTC epochs, like 'nowUtc'
    //       or 'EmEpoch::fromTime' (mktime) values. Use 'gmtime_r' (not 'localtime_r')
    //       to split it into date/time fields.
    template<typename T>
    static bool nowLocal(EmEpochBase<T>& currentTime) {
        if (isInitialized()) {
            time_t now = time(nullptr);
            currentTime.value = static_cast<T>(now + utcOffsetSec(now));
            return true;
        }
        return false;
    }

    // Get the current local time in milliseconds since 1970-01-01 00:00 "local wall clock"
    // (see 'nowLocal')
    static bool nowLocalMs(EmEpochAsMillisec& currentTimeMs) {
        if (isInitialized()) {
            struct timeval tv;
            gettimeofday(&tv, nullptr);
            const int64_t localSec = static_cast<int64_t>(tv.tv_sec) + utcOffsetSec(tv.tv_sec);
            currentTimeMs = EmEpochAsMillisec(localSec * 1000 + tv.tv_usec / 1000);
            return true;
        }
        return false;
    }

    // Returns the offset in seconds of the local time (set timezone, DST included)
    // from UTC at the given UTC epoch (e.g. +3600 for CET, +7200 for CEST)
    static int32_t utcOffsetSec(time_t utcTime) {
        struct tm local;
        if (localtime_r(&utcTime, &local) == nullptr) {
            return 0;
        }
        // Local date/time fields read as if they were UTC, minus the real UTC epoch
        return static_cast<int32_t>(fieldsAsUtcEpoch_(local) - static_cast<int64_t>(utcTime));
    }
    
    // Get the current local time as a struct tm based on set timezone (if any)
    static bool getUtcTime(struct tm& timeinfo) {
        if (isInitialized()) {
            time_t now = time(nullptr);
            gmtime_r(&now, &timeinfo);
            return true;
        }
        return false;
    }

    // Get the current local time as a struct tm based on set timezone (if any)
    static bool getLocalTime(struct tm& timeinfo) {
        if (isInitialized()) {
            time_t now = time(nullptr);
            localtime_r(&now, &timeinfo);
            return true;
        }
        return false;
    }

    // Get the up time since the device stated
    static EmLowResDuration getDeviceUpTime() {
        int64_t uptime_us = esp_timer_get_time();
        return EmLowResDuration(static_cast<uint32_t>(uptime_us/1000000));
    }    

private:
    // Seconds since 1970-01-01 00:00 of the given date/time fields, read as UTC
    // (portable 'timegm': not available on all toolchains)
    static int64_t fieldsAsUtcEpoch_(const struct tm& t) {
        // Days from civil date (proleptic Gregorian calendar, H. Hinnant's algorithm)
        int64_t y = static_cast<int64_t>(t.tm_year) + 1900;
        const int64_t m = t.tm_mon + 1; // 1..12
        y -= (m <= 2) ? 1 : 0;
        const int64_t era = (y >= 0 ? y : y - 399) / 400;
        const int64_t yoe = y - era * 400;                                  // [0, 399]
        const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + t.tm_mday - 1; // [0, 365]
        const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;          // [0, 146096]
        const int64_t days = era * 146097 + doe - 719468;
        return days * 86400 + t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
    }

    static bool setup_(const char* tz = nullptr,
                       const char* ntpServer1 = "pool.ntp.org",
                       const char* ntpServer2 = "time.nist.gov",
                       const char* ntpServer3 = nullptr);
    static bool start_();
    static void timeSyncNotificationCallback_(struct timeval *tv) {
        // Checking for a valid year as well since some other sw components might have set the time
        time_t now = tv->tv_sec;
        struct tm t;
        gmtime_r(&now, &t);
        if (t.tm_year > 120 && sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
            logInfo<100>("EmTime", "Time set to: %d-%02d-%02d %02d:%02d:%02d", 
                          t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                          t.tm_hour, t.tm_min, t.tm_sec);
            s_isInitialized.store(true);
        }
    }
    
    static void wifiEventCallback_(void* userArg, EmWiFiEventType event);
    
    // Member vars
    inline static ts_bool s_isStarted = false;
    inline static ts_bool s_isInitialized = false;
    inline static EmWiFiEventHandler s_wifiEventHandler = {wifiEventCallback_, nullptr};
};

#endif
#endif // EM_TIME_H