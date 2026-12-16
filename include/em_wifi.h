#ifndef __EM_WIFI_H__
#define __EM_WIFI_H__

#include <atomic>
#include <vector>
#include <algorithm>
#include <type_traits>

#include "esp_wifi.h"

#include "em_log.h"
#include "em_net.h"
#include "em_string.h"
#include "em_timeout.h"
#include "em_duration.h"
#include "em_threading.h"
#include "em_json_reader.h"
#include "em_json_writer.h"


enum class EmWiFiLevel: uint8_t {
    notConnected = 0,
    veryWeak     = 1,
    weak         = 2,
    fair         = 3,
    good         = 4,
    excellent    = 5
};

inline EmWiFiLevel getWiFiLevel(int8_t rssi) {
    if (rssi <= -100 || rssi >= 0) return EmWiFiLevel::notConnected;
    if (rssi >= -50) return EmWiFiLevel::excellent;
    if (rssi >= -60) return EmWiFiLevel::good;
    if (rssi >= -70) return EmWiFiLevel::fair;
    if (rssi >= -80) return EmWiFiLevel::weak;
    return EmWiFiLevel::veryWeak;  
}

inline const char* getWiFiLevelName(EmWiFiLevel level) {
    switch(level) {
        case EmWiFiLevel::notConnected: return "Not connected";
        case EmWiFiLevel::veryWeak:     return "Very weak";
        case EmWiFiLevel::weak:         return "Weak";
        case EmWiFiLevel::fair:         return "Fair";
        case EmWiFiLevel::good:         return "Good";
        case EmWiFiLevel::excellent:    return "Excellent";
    }
    return "Unknown";
}

// Limit of user defined APs 
#define WIFI_MAX_AP_CREDENTIALS 20

// WiFi Access Point Credential structure.
// The optional 'keepMeThreshold' is used to determine if the current connection 
// should be kept or if the system should try to connect to another APs.
// The use-case (which is mine real one) is when some APs might not have weak/intermittent 
// signal but others are connection with few data/moth plan (e.g. IoT SIMs).
// Setting it to 'EmWiFiLevel::notConnected' will always try to connect to another AP.
// The 'noInternetFreezeTimeout' is used to avoid trying to connect to an AP that has no internet connection.
struct EmWiFiApCredential {
    EmWiFiApCredential() {}
    EmWiFiApCredential(const char* ssid, 
                       const char* pwd)
     : ssid(ssid), password(pwd) {}
    EmWiFiApCredential(const char* ssid, 
                       const char* pwd,
                       EmWiFiLevel keepMeThreshold)
     : ssid(ssid), password(pwd), 
       keepMeThreshold(keepMeThreshold) {}
    EmWiFiApCredential(const char* ssid, 
                       const char* pwd,
                       EmWiFiLevel keepMeThreshold,
                       EmDuration noInternetFreeze)
     : ssid(ssid), password(pwd), 
       keepMeThreshold(keepMeThreshold), 
       noInternetFreezeTimeout(noInternetFreeze, true) {}

    EmWiFiApCredential(const EmWiFiApCredential& other) {
        ssid.set(other.ssid);
        password.set(other.password);
        keepMeThreshold = other.keepMeThreshold;
        noInternetFreezeTimeout = other.noInternetFreezeTimeout;
    }
    
    EmWiFiApCredential& operator=(const EmWiFiApCredential& other) {
        ssid.set(other.ssid); 
        password.set(other.password);
        keepMeThreshold = other.keepMeThreshold;
        noInternetFreezeTimeout = other.noInternetFreezeTimeout;
        return *this;
    }

    bool isEmpty() const {
        return ssid.isEmpty();
    }

    // True if the WiFi credential is connectable 
    // (i.e. if it doesn't have internet connection issues already detected in previous connection) 
    bool isConnectable() const {
        return noInternetFreezeTimeout.isExpired();
    }

    bool keepMe() const;
    bool keepMe(int rssi) const {
        if (keepMeThreshold == EmWiFiLevel::notConnected) {
            return false;
        }
        return getWiFiLevel(rssi) >= keepMeThreshold;
    }

    bool checkInternetConnection(EmNetInternetCheckType checkType);
    bool setInternetConnection(bool hasInternetConnection);

    void toJson(EmJsonWriter& apsJson) const;
    bool fromJson(const EmJsonReader& apsJson, const EmJsonInnerObj& scope = EmJsonInnerObj());

    EmStringS ssid;
    EmStringS password;
    // If the current connection level is equal or above this threshold, 
    // keep the connection and don't try to connect to another APs
    EmWiFiLevel keepMeThreshold = EmWiFiLevel::notConnected;
    // If this timeout is not expired, the connection loop will not try to connect to another APs
    EmTimeout noInternetFreezeTimeout = EmTimeout(EmDuration(0, 5, 0), true); // 5 minutes, elapsed
};

              
// WiFi event types
enum class EmWiFiEventType: uint8_t {
    connected = 0,
    disconnected = 1,
    scanBegin = 2,
    scanEnd = 3,
};

// WiFi Power Save mode
enum class EmWiFiPsMode: uint8_t {
    none = WIFI_PS_NONE,
    min = WIFI_PS_MIN_MODEM,
    max = WIFI_PS_MAX_MODEM,
};    

// WiFi antenna type (if supported!)
enum class EmWiFiAntennaType: uint8_t {
    internal = 0,
    external = 1
};

// WiFi event callback prototype
// NOTE:
// Call 'setMarkedForRemoval' within the call back if you want to remove the handler.
typedef void (*EmWiFiEventCallback)(void* userArg, EmWiFiEventType type);

// WiFi event handler
struct EmWiFiEventHandler {
    EmWiFiEventHandler(EmWiFiEventCallback callback, void* userArg)
     : callback(callback), userArg(userArg), 
       m_id(++m_nextHandlerId), m_markedForRemoval(false) {}

    EmWiFiEventCallback callback;
    void* userArg;

    uint32_t id() const { return m_id; }

    // Marks this handler for removal: it is also marked in the 'EmWiFi' handler pool
    // (handlers are stored by copy), so it is removed after the current event raise.
    inline void setMarkedForRemoval();

    bool markedForRemoval() const {
        return m_markedForRemoval;
    }

protected:
    friend class EmWiFi;
    uint32_t m_id;
    bool m_markedForRemoval;
    static std::atomic<uint32_t> m_nextHandlerId;
};


// NOTE:
// -----
// Define 'EM_XIAO_C6' in case you're using a 'Seeed XIAO C6' board
// in order to use 'switchAntenna' method


// This class manages Wi-Fi connections and orchestrates scanning and  
// connecting to the best available network from a pool of credentials.
class EmWiFi {
public:
    EmWiFi() = delete;   

    static void init(EmWiFiPsMode powerSaveMode=EmWiFiPsMode::none, 
                     EmWiFiAntennaType antennaType=EmWiFiAntennaType::internal,
                     const char* hostname=nullptr,
                     EmNetInternetCheckType internetCheckType=EmNetInternetCheckType::udp,
                     EmDuration internetCheckTimeout=EmDuration(0, 5, 0)); // 5 minutes

    static bool switchAntenna(EmWiFiAntennaType antennaType);


    // Add a new network configuration to the AP list.
    static bool addAP(const EmWiFiApCredential& ap);
    static bool addAP(const char* ssid, 
                      const char* pwd,
                      EmWiFiLevel keepMeThreshold = EmWiFiLevel::notConnected, // No threshold
                      EmDuration noInternetFreeze = EmDuration(0, 5, 0)) {     // 5 minutes timeout
        return addAP(EmWiFiApCredential(ssid, pwd, keepMeThreshold, noInternetFreeze));
    }

    
    // Resets the defined APs
    static void resetApPool() {
        EmMutexLock lock(m_networkMutex);
        m_networks.clear();
        m_currentSsid.clear();
    }
    
    // Returns the number of defined APs
    static int8_t getApCount() {
        EmMutexLock lock(m_networkMutex);
        return static_cast<int8_t>(m_networks.size());
    }

    // Add a new event handler to the WiFi object.
    // NOTES:
    //  - Call 'setMarkedForRemoval' within the call back if you want to remove
    //    the handler within the event callback.
    //  - Keep the event handler callback execution fast, since it blocks other event handlers!
    static void addEventHandler(EmWiFiEventHandler handler) {
        EmMutexLock lock(m_eventsMutex);
        m_eventHandlers.push_back(handler);
    }

    // Removes an existing event handler from the WiFi object.
    static void removeEventHandler(const EmWiFiEventHandler& handler) {
        removeEventHandler(handler.id());
    }
    static void removeEventHandler(uint32_t id) {
        EmMutexLock lock(m_eventsMutex);
        m_eventHandlers.erase(
            std::remove_if(
                m_eventHandlers.begin(),
                m_eventHandlers.end(),
                [id](const EmWiFiEventHandler& h)
                {
                    return h.id() == id;
                }),
            m_eventHandlers.end());
    }

    // Clears the event handlers pool
    static void clearEventHandlers() {
        EmMutexLock lock(m_eventsMutex);
        m_eventHandlers.clear();
    }

    // Start the WiFi connection check loop.
    // The loop will check each 'checkIntervalSec' if WiFi is 
    // not connected or the level is equal or below the 'minCheckLevel'.  
    static bool startConnectionLoop(uint16_t checkIntervalSec = 60,
                                    EmWiFiLevel minCheckLevel = EmWiFiLevel::fair);
    
    // Stops the WiFi connection check loop.
    // The loop task exits by itself (never killed while holding a lock); this call
    // waits up to 'waitTime' for it (no wait when called by the loop task itself).
    static void stopConnectionLoop(EmDuration waitTime = EmDuration(0, 0, 15));

    // Connects to an Access Point
    static void connect(const char* ssid, 
                        const char* password, 
                        EmDuration waitTime = EmDuration(1000));
    
    // Disconnects from current Access Point 
    static void disconnect();

    static bool isInitialized() {
        EmMutexLock lock(m_initMutex);
        return m_netif != nullptr;
    }

    static bool isConnectionLoopRunning() {
        return m_taskHandle != nullptr;
    }

    static bool isConnected() {
        return m_connected;
    }

    static bool isNotConnected() {
        return !EmWiFi::isConnected();
    }

    static bool hasInternetConnection() {
        if (!isConnected()) {
            return false; // No need to run a (blocking) check without WiFi connection
        }
        if (m_internetCheckTimeout.isExpired(true)) {
            m_hasInternetConnection = EmNet::checkInternetConnection(m_internetCheckType);
        }
        return m_hasInternetConnection;
    }

    static bool hasNoInternetConnection() {
        return !hasInternetConnection();
    }

    static const char* getSsid(EmStringS& ssid) {
        getCurrentSsid_(ssid);
        return ssid.c_str();
    }   

    // Returns 0 if not conected of the negative RSSI db value of the current connection.
    static int8_t getRssi() {
        if (!EmWiFi::isConnected()) {
            return 0;
        }
        wifi_ap_record_t ap_info;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            return ap_info.rssi;
        }
        return 0;
    }

    static EmWiFiLevel getWiFiLevel() {
        if (!EmWiFi::isConnected()) {
            return EmWiFiLevel::notConnected;
        }
        return ::getWiFiLevel(getRssi());
    }

    static const char* getWiFiLevelName() {
        if (!EmWiFi::isConnected()) {
            return "Not connected";
        }
        return ::getWiFiLevelName(getWiFiLevel());
    }
    
protected:
    static bool getBestNetwork_(EmWiFiApCredential& bestNetwork);
    static void startApConnectionLoop_() {
        // Notify the connection loop to check for another AP immediately
        TaskHandle_t taskHandle = EmWiFi::m_taskHandle;
        if (taskHandle != nullptr) {
            xTaskNotifyGive(taskHandle);
        }
    }
    // Runs the internet check requested by the IP_EVENT_STA_GOT_IP event, if any.
    // Called by the connection loop task (and by 'connect' wait loop), NEVER by the system event task.
    static void processPendingInternetCheck_();
    static void clearCurrentSsid_() {
        EmMutexLock lock(m_networkMutex);
        m_currentSsid.clear();
    }
    static void setCurrentSsid_(const EmStringBase& ssid) {
        setCurrentSsid_(ssid.c_str());
    }
    static void setCurrentSsid_(const char* ssid) {
        EmMutexLock lock(m_networkMutex);
        m_currentSsid.set(ssid);
    }
    static bool getCurrentSsid_(EmStringBase& ssid) {
        EmMutexLock lock(m_networkMutex);
        ssid.set(m_currentSsid);
        return ssid.isNotEmpty();
    }
    static bool isCurrentSsid_(const EmStringBase& ssid) {
        return isCurrentSsid_(ssid.c_str());
    }
    static bool isCurrentSsid_(const char* ssid) {
        EmMutexLock lock(m_networkMutex);
        return m_currentSsid == ssid;
    }
    static bool hasCurrentSsid_() {
        EmMutexLock lock(m_networkMutex);
        return m_currentSsid.isNotEmpty();
    }


    static bool canKeepCurrentCredential_() {
        if (!hasCurrentSsid_()) {
            return false;
        }
        int8_t rssi = getRssi();
        EmMutexLock lock(m_networkMutex);
        for (const auto& credential : m_networks) {
            if (credential.ssid == m_currentSsid) {
                return credential.keepMe(rssi);
            }
        }
        return false;
    }

    static bool checkCurrentCredentialInternetConnection_() {
        if (!hasCurrentSsid_()) {
            return false;
        }
        
        // We still not mark as connected so we AVOID checking; EmWiFi::isConnected()!
        bool hasInternetConnection = EmNet::checkInternetConnection(m_internetCheckType);

        EmMutexLock lock(m_networkMutex);
        for (auto& credential : m_networks) {
            if (credential.ssid == m_currentSsid) {
                return credential.setInternetConnection(hasInternetConnection);
            }
        }
        return false;
    }

    static bool hasNetworks_() {
        EmMutexLock lock(m_networkMutex);
        return !m_networks.empty();
    }

    static void raiseEvent_(EmWiFiEventType type) {
        // Callbacks are called WITHOUT holding the lock, so a callback can call
        // 'addEventHandler' or 'removeEventHandler' without deadlock.
        // We go through a snapshot of the handler ids: a handler removed (or marked
        // for removal) by a previous callback is not called, no handler is skipped.
        // Handlers added during this raise are called from the next event on.
        std::vector<uint32_t> ids;
        {
            EmMutexLock lock(m_eventsMutex);
            ids.reserve(m_eventHandlers.size());
            for (const auto& h : m_eventHandlers) {
                ids.push_back(h.id());
            }
        }
        for (uint32_t id : ids) {
            EmWiFiEventCallback cb = nullptr;
            void* arg = nullptr;
            {
                EmMutexLock lock(m_eventsMutex);
                for (const auto& h : m_eventHandlers) {
                    if (h.id() == id) {
                        if (!h.markedForRemoval()) {
                            cb = h.callback;
                            arg = h.userArg;
                        }
                        break;
                    }
                }
            }
            if (cb != nullptr) {
                cb(arg, type);
            }
        }
        // Remove user marked event handler
        EmMutexLock lock(m_eventsMutex);
        m_eventHandlers.erase(
            std::remove_if(
                m_eventHandlers.begin(),
                m_eventHandlers.end(),
                [](const EmWiFiEventHandler& h)
                {
                    return h.markedForRemoval();
                }),
            m_eventHandlers.end());        
    }

    // Marks the stored handler with the given id for removal (see 'EmWiFiEventHandler::setMarkedForRemoval')
    static void markEventHandlerForRemoval_(uint32_t id) {
        EmMutexLock lock(m_eventsMutex);
        for (auto& h : m_eventHandlers) {
            if (h.id() == id) {
                h.m_markedForRemoval = true;
                break;
            }
        }
    }
    friend struct EmWiFiEventHandler;

    // Initializes WiFi with default settings if not already done,
    // without changing the settings given by the user to 'init'
    static void ensureInit_();
    static void initCore_(EmWiFiPsMode powerSaveMode,
                          EmWiFiAntennaType antennaType,
                          const char* hostname);

    static void eventHandler_(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);
    static void wifiTaskCore_(void* pvParameters);

    inline static EmMutex m_initMutex;
    inline static esp_netif_t* m_netif = nullptr;
    inline static EmStringS m_currentSsid; // Needed in case of direct user connect(...) call!

    inline static EmMutex m_networkMutex;
    inline static std::vector<EmWiFiApCredential> m_networks;

    inline static EmMutex m_eventsMutex;
    inline static std::vector<EmWiFiEventHandler> m_eventHandlers;
    inline static std::atomic<TaskHandle_t> m_taskHandle = nullptr;
    inline static std::atomic<bool> m_stopRequested = false; // Connection loop task exit request

    inline static std::atomic<uint16_t> m_checkIntervalSec = 0;
    inline static std::atomic<EmWiFiLevel> m_checkLevel = EmWiFiLevel::notConnected;
    inline static std::atomic<bool> m_connected = false;
    inline static std::atomic<bool> m_hasInternetConnection = false;
    inline static std::atomic<bool> m_internetCheckPending = false; // Got IP, internet check to be done
    inline static std::atomic<uint32_t> m_linkGeneration = 0;       // Incremented on each disconnection
    inline static EmTimeout m_internetCheckTimeout = EmTimeout(EmDuration(0, 5, 0), true);  // % minutes to check for internet connection
    inline static EmNetInternetCheckType m_internetCheckType = EmNetInternetCheckType::udp;
};

inline bool EmWiFiApCredential::keepMe() const { return keepMe(EmWiFi::getRssi()); }

inline void EmWiFiEventHandler::setMarkedForRemoval() {
    m_markedForRemoval = true;
    EmWiFi::markEventHandlerForRemoval_(m_id);
}


#endif
