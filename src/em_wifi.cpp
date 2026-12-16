#include "em_wifi.h"

#include "em_net.h"

#ifdef EM_XIAO_C6
    #include "em_gpio.h"
    // Define the internal XIAO antenna routing pins
    #define XIAO_WIFI_ENABLE       3
    #define XIAO_WIFI_ANT_CONFIG   14
#endif
#include <freertos/task.h>

std::atomic<uint32_t> EmWiFiEventHandler::m_nextHandlerId = 0;

bool EmWiFiApCredential::checkInternetConnection(EmNetInternetCheckType connectType) {
    if (!EmWiFi::isConnected()) {
        // Wifi not connected, no need to check internet connection!
        return false;
    }   
    return setInternetConnection(EmNet::checkInternetConnection(connectType));
}    

bool EmWiFiApCredential::setInternetConnection(bool hasInternetConnection) {
    if (hasInternetConnection) {
        // This AP has internet connection!
        noInternetFreezeTimeout.setExpired();
        return true;
    }
    // No internet connection, lets mark this AP as not connectable for  
    // a while to avoid trying to connect to it again and again
    noInternetFreezeTimeout.restart();
    return false;
}

void EmWiFiApCredential::toJson(EmJsonWriter& apsJson) const {
    // Starts the new AP dict (lets keep short dict keys!)
    apsJson.beginObject();
    apsJson.addString("ssid", ssid);
    apsJson.addString("pwd", password);
    apsJson.addInt("keep", (int)keepMeThreshold);
    apsJson.addInt("noInt", (int)noInternetFreezeTimeout.getDuration().seconds());
    apsJson.end(); // We MUST not finalize this json!
}

bool EmWiFiApCredential::fromJson(const EmJsonReader& apsJson, const EmJsonInnerObj& scope) {
    if (!apsJson.getString("ssid", ssid, scope)) {
        return false;
    }
    if (!apsJson.getString("pwd", password, scope)) {
        return false;
    }
    if (!apsJson.getInt("keep", keepMeThreshold, scope)) {
        return false;
    }
    uint32_t secs;
    if (!apsJson.getInt("noInt", secs, scope)) {
        return false;
    }
    noInternetFreezeTimeout.setTimeout(secs*1000);
    noInternetFreezeTimeout.setExpired();
    return true;
}


bool EmWiFi::switchAntenna(EmWiFiAntennaType antennaType) {
#if defined(ARDUINO_SEEED_XIAO_ESP32C6) || defined(EM_XIAO_C6)
    pinMode(XIAO_WIFI_ANT_CONFIG, OUTPUT);
    digitalWrite(XIAO_WIFI_ANT_CONFIG, antennaType == EmWiFiAntennaType::internal ? 0 : 1);
    tDelay(50, true);
    return true;
#elif defined(ARDUINO_SEEED_XIAO_ESP32S3) || defined(EM_XIAO_S3)
    return (antennaType == EmWiFiAntennaType::external);
#endif
    return false;
}

void EmWiFi::init(EmWiFiPsMode powerSaveMode, 
                  EmWiFiAntennaType antennaType,
                  const char* hostname,
                  EmNetInternetCheckType internetCheckType,
                  EmDuration internetCheckTimeout) {
    EmMutexLock lock(m_initMutex);
    m_internetCheckType = internetCheckType;
    m_internetCheckTimeout = EmTimeout(internetCheckTimeout, true);
    initCore_(powerSaveMode, antennaType, hostname);
}

void EmWiFi::ensureInit_() {
    EmMutexLock lock(m_initMutex);
    // Default settings, only used if 'init' was never called
    initCore_(EmWiFiPsMode::none, EmWiFiAntennaType::internal, nullptr);
}

void EmWiFi::initCore_(EmWiFiPsMode powerSaveMode,
                       EmWiFiAntennaType antennaType,
                       const char* hostname) {
    // NOTE: 'm_initMutex' MUST be locked by the caller
    if (m_netif != nullptr) {
        // already initialized!
        return;
    }
    logDebug("EmWiFi", "Initializing WiFi...");

#ifdef EM_XIAO_C6
    pinMode(XIAO_WIFI_ENABLE, OUTPUT);
    digitalWrite(XIAO_WIFI_ENABLE, 0); // LOW powers ON the switch component
    tDelay(100, true); // Requested delay before antenna selection
#endif

    switchAntenna(antennaType);

    // Initialize the Idf underlying TCP/IP stack
    EmNet::init();
    
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    // Configure and start the Idf WiFi handling
    m_netif = esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    if (hostname) {
        esp_netif_set_hostname(m_netif, hostname); 
    }
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &EmWiFi::eventHandler_,
                                                        nullptr,
                                                        nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &EmWiFi::eventHandler_,
                                                        nullptr,
                                                        nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_LOST_IP,
                                                        &EmWiFi::eventHandler_,
                                                        nullptr,
                                                        nullptr));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_ps(static_cast<wifi_ps_type_t>(powerSaveMode)));
    ESP_ERROR_CHECK(esp_wifi_start());
}

bool EmWiFi::addAP(const EmWiFiApCredential& ap) {
    EmMutexLock lock(m_networkMutex);
    if (m_networks.size() < WIFI_MAX_AP_CREDENTIALS && ap.ssid.isNotEmpty()) {
        m_networks.push_back(ap);
        return true;
    }
    return false;
}

bool EmWiFi::startConnectionLoop(uint16_t checkIntervalSec, EmWiFiLevel checkLevel) {
    // In case not initialized!
    ensureInit_();

    m_checkIntervalSec = checkIntervalSec > 0 ? checkIntervalSec : 60;
    m_checkLevel = checkLevel;

    EmMutexLock lock(m_initMutex); // Avoid concurrent task creations
    if (m_taskHandle == nullptr) {
        m_stopRequested = false;
        // Creates a background task running on Core 0 to leave Core 1 free for your loop()
        TaskHandle_t taskHandle = nullptr;
        BaseType_t res = xTaskCreatePinnedToCore(
            EmWiFi::wifiTaskCore_, // Function to execute
            "EmWiFi_task",         // Name of task
            8192,                  // Stack size in BYTES (ESP-IDF FreeRTOS uses bytes, not words!)
                                   // Large enough for the internet check (also the TCP/HTTP one)
                                   // and the 'connected' event handlers running in this task
            nullptr,               // Parameter passed to the task
            1,                     // Task priority
            &taskHandle,           // Task handle
            0                      // Core ID (0)
        );
        if (res != pdPASS) {
            logError("EmWiFi", "Connection loop task creation failed!");
            return false;
        }
        m_taskHandle = taskHandle;
        return true;
    }
    return false;
}

void EmWiFi::stopConnectionLoop(EmDuration waitTime) {
    TaskHandle_t taskHandle = m_taskHandle;
    if (taskHandle == nullptr) {
        return;
    }
    // Ask the task to exit and wake it up
    m_stopRequested = true;
    xTaskNotifyGive(taskHandle);
    if (taskHandle == xTaskGetCurrentTaskHandle()) {
        return; // Called by the loop task itself (e.g. event handler): it exits on return
    }
    EmTimeout stopTimeout(waitTime);
    while (m_taskHandle != nullptr && stopTimeout.isNotExpired()) {
        tDelay(50, true);
    }
    if (m_taskHandle != nullptr) {
        logWarning("EmWiFi", "Connection loop task still busy: it will exit later");
    }
}

void EmWiFi::connect(const char* ssid, const char* password, EmDuration waitTime) {
    // In case not initialized!
    ensureInit_();

    logDebug<100>("EmWiFi", "Connecting to '%s'...", ssid);

    // Need to disconnect first?
    if (EmWiFi::isConnected()) {
        esp_wifi_disconnect();
        logDebug("EmWiFi", "Disconnecting...");
        EmTimeout disconnectionTimeout(1000);
        while (EmWiFi::isConnected() && disconnectionTimeout.isNotExpired()) {
            tDelay(20, true); 
        }
    }

    wifi_config_t wifi_config = {};
    wifi_config.sta.scan_method = WIFI_FAST_SCAN;
    wifi_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    strncpy(reinterpret_cast<char*>(wifi_config.sta.ssid), ssid, sizeof(wifi_config.sta.ssid));
    strncpy(reinterpret_cast<char*>(wifi_config.sta.password), password, sizeof(wifi_config.sta.password));    
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    esp_wifi_connect();
    setCurrentSsid_(ssid);
    // Lets wait extra time for this new connection
    EmTimeout conTimeout(waitTime);
    while (!isConnected() && !conTimeout.isExpired(false)) {
        // When 'connect' runs in the connection loop task, the internet check requested
        // by IP_EVENT_STA_GOT_IP must be done here (the task is busy waiting in this loop)
        processPendingInternetCheck_();
        if (!hasCurrentSsid_()) {
            break; // Internet check failed: AP was disconnected, no need to wait
        }
        tDelay(100, true);
    }
}

void EmWiFi::processPendingInternetCheck_() {
    // Only one task runs the check (i.e. connection loop task or a user task waiting in 'connect')
    if (!m_internetCheckPending.exchange(false)) {
        return;
    }
    const uint32_t linkGeneration = m_linkGeneration;
    logDebug("EmWiFi", "Checking internet connection...");
    const bool hasInternet = checkCurrentCredentialInternetConnection_();
    if (linkGeneration != m_linkGeneration) {
        // WiFi got disconnected during the check: the disconnection event already handled it
        logDebug("EmWiFi", "Disconnected during internet check");
        return;
    }
    if (!hasInternet) {
        logDebug("EmWiFi", "No internet connection: looking for another AP");
        EmWiFi::disconnect();
        // Notify the connection loop to check for another AP immediately
        EmWiFi::startApConnectionLoop_();
        return;
    }
    // Internet check just succeeded: no need for the periodic check to run it again now
    m_hasInternetConnection = true;
    m_internetCheckTimeout.restart();
    m_connected = true;
    EmWiFi::raiseEvent_(EmWiFiEventType::connected);
}

void EmWiFi::disconnect() {
    m_connected = false;
    esp_wifi_disconnect();
    clearCurrentSsid_();
}

void EmWiFi::eventHandler_(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t* d = (wifi_event_sta_disconnected_t*)event_data;
        logDebug<100>("EmWiFi", "Disconnected! [Reason: %d]", d->reason);
        m_internetCheckPending = false; // Any pending check is no more valid
        ++m_linkGeneration;             // Invalidates any running check
        m_connected = false;
        EmWiFi::raiseEvent_(EmWiFiEventType::disconnected);
        EmWiFi::startApConnectionLoop_();
    } else
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        logDebug("EmWiFi", "Connected!");
        // Wait for IP_EVENT_STA_GOT_IP to set m_connected = true
        m_connected = false; 
    } else
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        logDebug("EmWiFi", "Got IP!");
        TaskHandle_t taskHandle = EmWiFi::m_taskHandle;
        if (taskHandle == nullptr) {
            // No connection loop task: the (blocking) internet check MUST NOT run in this
            // system event task, so the connection is accepted without checking it.
            m_connected = true;
            EmWiFi::raiseEvent_(EmWiFiEventType::connected);
            return;
        }
        // The internet check is done by the connection loop task (see 'processPendingInternetCheck_').
        // 'm_connected' stays false until the check succeeds.
        m_internetCheckPending = true;
        xTaskNotifyGive(taskHandle);
    } else
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_LOST_IP) {
        // Still associated to the AP but without IP (e.g. DHCP lease not renewed):
        // nothing can be sent, so lets go through a full disconnection/reconnection.
        // The WIFI_EVENT_STA_DISCONNECTED event will raise the 'disconnected' event.
        logDebug("EmWiFi", "Lost IP!");
        m_internetCheckPending = false; // Any pending check is no more valid
        ++m_linkGeneration;             // Invalidates any running check
        m_connected = false;
        esp_wifi_disconnect();
    }
}

bool EmWiFi::getBestNetwork_(EmWiFiApCredential& bestNetwork) {
    // Any user defined network?
    if (!hasNetworks_()) {
        return false;
    }

    // Scan for available networks
    raiseEvent_(EmWiFiEventType::scanBegin);
    wifi_scan_config_t scan_config = {};
    scan_config.show_hidden = false;                // No hidden SSIDs
    scan_config.scan_type = WIFI_SCAN_TYPE_PASSIVE; // We don't want disconnections
    scan_config.scan_time.passive = 300;            // max_ms_per_channel
    esp_err_t ret = esp_wifi_scan_start(&scan_config, true);
    if (ret != ESP_OK) {
        logDebug<100>("EmWiFi", "Scan failed: %s", esp_err_to_name(ret));
        raiseEvent_(EmWiFiEventType::scanEnd);
        return false;
    }
    uint16_t scanResult = 0;
    esp_wifi_scan_get_ap_num(&scanResult);
    if (scanResult == 0) {
        esp_wifi_clear_ap_list();
        raiseEvent_(EmWiFiEventType::scanEnd);
        return false;
    }
    // Check if any network matches and take the best one
    bool networkFound = false;
    bool keepMeNetworkFound = false;
    int8_t highestRssi = -127;
    wifi_ap_record_t scannedAp;
    for (int i = 0; i < scanResult && !keepMeNetworkFound; i++) {
        if (esp_wifi_scan_get_ap_record(&scannedAp) == ESP_OK) {
            logDebug<100>("EmWiFi", "Found '%s' network [%d]", 
                          scannedAp.ssid, 
                          (int)scannedAp.rssi);
            EmMutexLock lock(m_networkMutex);
            for (auto& _network : m_networks) {
                if (_network.isConnectable() &&
                    _network.ssid.equals(reinterpret_cast<char*>(scannedAp.ssid))) {
                    // Check the credential 'keep me' threshold, if any is defined
                    keepMeNetworkFound = _network.keepMe(scannedAp.rssi);
                    if (keepMeNetworkFound || scannedAp.rssi > highestRssi) {
                        highestRssi = scannedAp.rssi;
                        bestNetwork.ssid.set(_network.ssid);
                        bestNetwork.password.set(_network.password);
                        networkFound = true;
                        if (keepMeNetworkFound) {
                            logDebug<100>("EmWiFi", "Found a 'keep me' network: '%s'", 
                                          bestNetwork.ssid.c_str());
                            break; // No need to check other networks
                        }
                    }
                }
            }
        }
    }
    if (networkFound) {
        logDebug<100>("EmWiFi", "Best network: '%s'", bestNetwork.ssid.c_str());
    }
    esp_wifi_clear_ap_list();
    raiseEvent_(EmWiFiEventType::scanEnd);
    return networkFound;
}

void EmWiFi::wifiTaskCore_(void*) {
    UBaseType_t minFreeStack = 0; // Last logged stack high water mark
    // Loop until 'stopConnectionLoop' is called
    while (!EmWiFi::m_stopRequested) {
        // Internet check requested by IP_EVENT_STA_GOT_IP (if any)
        EmWiFi::processPendingInternetCheck_();

        // Log the minimum free stack ever reached by this task (in bytes on ESP-IDF), only when it changes
        UBaseType_t freeStack = uxTaskGetStackHighWaterMark(nullptr);
        if (freeStack != minFreeStack) {
            minFreeStack = freeStack;
            logDebug<60>("EmWiFi", "Task min free stack: %u bytes", static_cast<unsigned>(freeStack));
        }

        if (EmWiFi::hasNetworks_() &&                          // Any user defined AP
            (EmWiFi::isNotConnected() ||                        // Is WiFi disconnected
             EmWiFi::hasNoInternetConnection() ||               // No internet connection
             EmWiFi::getWiFiLevel() <= EmWiFi::m_checkLevel)) { // Is WiFi level poor
            // Clear current network ssid if disconnected
            if (EmWiFi::isNotConnected()) {
                EmWiFi::clearCurrentSsid_();
            }
            // Check the current credential "keep me" threshold, if any is defined
            if (!EmWiFi::canKeepCurrentCredential_()) {
                // Get the best user defined AP if any is found
                EmWiFiApCredential bestNetwork;
                if (EmWiFi::getBestNetwork_(bestNetwork) &&      // Any network found
                    !EmWiFi::isCurrentSsid_(bestNetwork.ssid)) { // Different than this one
                    EmWiFi::connect(bestNetwork.ssid.c_str(), 
                                    bestNetwork.password.c_str(), 
                                    EmDuration(0,0,10));  // Lets wait 10 seconds
                }
            }
        }
        // Wait timeout or event notification to check again
        xTaskNotifyWait(0x00, 
                        ULONG_MAX, 
                        nullptr, 
                        pdMS_TO_TICKS(EmWiFi::m_checkIntervalSec*1000));
    }
    logDebug("EmWiFi", "Connection loop task stopped");
    EmWiFi::m_taskHandle = nullptr;
    // An IP got just before the handle reset would wait forever for its internet
    // check: accept it unchecked, as done without a connection loop task.
    if (EmWiFi::m_internetCheckPending.exchange(false)) {
        EmWiFi::m_connected = true;
        EmWiFi::raiseEvent_(EmWiFiEventType::connected);
    }
    vTaskDelete(nullptr);
}
