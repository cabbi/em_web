#include "em_ble_server.h"

#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

#include "em_sbo_buffer.h"

void EmBleServer::init(const EmStringBase& deviceName, uint32_t passkey) {
    if (m_isInitialized) return;

    // Keep our own copy of the name: the given string might not outlive the server
    size_t nameLen = deviceName.length();
    if (nameLen > MAX_DEVICE_NAME_LEN) {
        ESP_LOGW(TAG, "Device name truncated to %u chars", static_cast<unsigned>(MAX_DEVICE_NAME_LEN));
        nameLen = MAX_DEVICE_NAME_LEN;
    }
    memcpy(m_rawDeviceName, deviceName.c_str(), nameLen);
    m_rawDeviceName[nameLen] = '\0';
    m_deviceNameLen = static_cast<uint8_t>(nameLen);
    m_passkey = passkey;

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(nimble_port_init());

    ble_hs_cfg.sync_cb = EmBleServer::onStackSync_;
    ble_hs_cfg.reset_cb = EmBleServer::onStackReset_;
    ble_hs_cfg.gatts_register_cb = EmBleServer::gattRegisterCallback_;

    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_ONLY; 
    ble_hs_cfg.sm_bonding = 1;                     
    ble_hs_cfg.sm_mitm = 1;                        
    ble_hs_cfg.sm_sc = 1;                          
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    m_isInitialized = true;
}

bool EmBleServer::addService(EmBleService& service) {
    if (!m_isInitialized || m_started) {
        return false;
    }
    m_services.push_back(&service);
    return true;
}

bool EmBleServer::start() {
    if (!m_isInitialized || m_started) {
        return false;
    }
    // Dynamic conversion mapping layout of C++ Tree objects into continuous plain C tables
    if (!initGattServices_()) {
        return false;
    }
    m_started = true;

    // Spawns thread controller running background core operations
    nimble_port_freertos_init(EmBleServer::nimbleHostTask_);

    return true;
}

bool EmBleServer::stop() {
    if (!m_isInitialized || !m_started) {
        return false;
    }

    ESP_LOGW(TAG, "Executing full BLE Server shutdown sequence...");

    // Terminate any active smartphone connections if they exist
    if (m_connHandle != BLE_HS_CONN_HANDLE_NONE) {
        // Disconnect with a standard remote user termination error code
        ble_gap_terminate(m_connHandle, BLE_ERR_REM_USER_CONN_TERM);
        m_connHandle = BLE_HS_CONN_HANDLE_NONE;
    }

    // Turn off the radio transmission signals
    stopAdvertising_();

    // Stop the NimBLE host stack and de-initialize the hardware controller
    // This safely stops the blocking 'nimble_port_run()' loop inside our OS task
    int rc = nimble_port_stop();
    if (rc != 0) {
        ESP_LOGE(TAG, "Error stopping NimBLE port: %d", rc);
    }

    // Safely kill the FreeRTOS background thread task and release memory allocations
    nimble_port_deinit();

    m_started = false;
    ESP_LOGI(TAG, "BLE Server completely stopped. Hardware and stack are offline.");
    return true;
}

// 0x2901 is the standard 16-bit UUID for a Characteristic User Description (CUD).
// NimBLE keeps the pointer: it MUST outlive the registration (static storage).
static const ble_uuid16_t s_cudUuid = BLE_UUID16_INIT(0x2901);

bool EmBleServer::initGattServices_() {
    // Check the static tables capacity first (they have no bounds otherwise)
    if (getServiceCount() > MAX_SERVICES) {
        ESP_LOGE(TAG, "Too many services: %u (max %u)",
                 static_cast<unsigned>(getServiceCount()), static_cast<unsigned>(MAX_SERVICES));
        return false;
    }
    size_t charEntries = 0;
    size_t descEntries = 0;
    for (EmBleService* svc : m_services) {
        charEntries += svc->getCharCount() + 1; // + service terminator
        descEntries += svc->getCharCount() * 2; // description + terminator
    }
    if (charEntries > MAX_CHAR_ENTRIES || descEntries > MAX_DESC_ENTRIES) {
        ESP_LOGE(TAG, "Too many characteristics (%u table entries, max %u)",
                 static_cast<unsigned>(charEntries), static_cast<unsigned>(MAX_CHAR_ENTRIES));
        return false;
    }

    ble_svc_gap_init();
    ble_svc_gatt_init();

    size_t flatCharIdx = 0;
    size_t flatDescIdx = 0;

    for (size_t s = 0; s < getServiceCount(); ++s) {
        EmBleService* currentSvc = m_services[s];
        size_t serviceCharStartIdx = flatCharIdx;

        for (size_t c = 0; c < currentSvc->getCharCount(); ++c) {
            EmBleCharacteristic* currentChr = currentSvc->getCharacteristic(c);

            // 1. The user description descriptor followed by its list terminator
            m_runtimeDescDefinitions[flatDescIdx] = {};
            m_runtimeDescDefinitions[flatDescIdx].uuid = &s_cudUuid.u;
            m_runtimeDescDefinitions[flatDescIdx].att_flags = BLE_ATT_F_READ;
            m_runtimeDescDefinitions[flatDescIdx].access_cb = EmBleServer::descriptorAccessCallback_;
            m_runtimeDescDefinitions[flatDescIdx].arg = currentChr;
            m_runtimeDescDefinitions[flatDescIdx + 1] = {}; // Terminator

            // 2. Map out the characteristic definitions securely
            m_runtimeCharDefinitions[flatCharIdx] = {};
            m_runtimeCharDefinitions[flatCharIdx].uuid = currentChr->getUuid();
            m_runtimeCharDefinitions[flatCharIdx].access_cb = EmBleServer::characteristicAccessCallback_;
            m_runtimeCharDefinitions[flatCharIdx].arg = currentChr;
            m_runtimeCharDefinitions[flatCharIdx].descriptors = &m_runtimeDescDefinitions[flatDescIdx];
            m_runtimeCharDefinitions[flatCharIdx].flags = static_cast<int>(currentChr->getProperties());

            flatCharIdx++;
            flatDescIdx += 2;
        }

        // Clean layout boundary terminator mapping entry
        memset(&m_runtimeCharDefinitions[flatCharIdx++], 0, sizeof(struct ble_gatt_chr_def));

        // 3. Map out the service definition row parameters
        m_runtimeGattTable[s] = {};
        m_runtimeGattTable[s].type = BLE_GATT_SVC_TYPE_PRIMARY;
        m_runtimeGattTable[s].uuid = currentSvc->getUuid();
        m_runtimeGattTable[s].characteristics = &m_runtimeCharDefinitions[serviceCharStartIdx];
    }
    
    // Set table end marker layout configuration rules
    memset(&m_runtimeGattTable[getServiceCount()], 0, sizeof(struct ble_gatt_svc_def));

    // Register our newly constructed flat tables into the NimBLE core
    ESP_ERROR_CHECK(ble_gatts_count_cfg(m_runtimeGattTable));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(m_runtimeGattTable));
    return true;
}

int EmBleServer::characteristicAccessCallback_(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt* ctxt, void* arg) {
    EmBleCharacteristic* targetChr = static_cast<EmBleCharacteristic*>(arg);
    if (!targetChr) return BLE_ATT_ERR_REQ_NOT_SUPPORTED;

    switch (ctxt->op) {
        case BLE_GATT_ACCESS_OP_READ_CHR: {
            // Lets try to write to a stack buffer to avoid heap allocation for most of the requests
            // (unknown data length: read up to the stack buffer size)
            EmSboBuffer <uint8_t, 64> buf(targetChr->getDataLen() > 0 ? targetChr->getDataLen() : 64);
            uint16_t actualDataLen = targetChr->executeRead_(buf.getBuffer(), buf.getMaxSize());
            
            if (actualDataLen > buf.getMaxSize()) {
                ESP_LOGE("EmBleServer", "CRITICAL OVERFLOW Gating applied on characteristic read sequence!");
                actualDataLen = buf.getMaxSize();
            }
            
            if (actualDataLen > 0) {
                // Safely append the raw bytes from our stack buffer into NimBLE's network packet buffer (mbuf)
                int rc = os_mbuf_append(ctxt->om, buf.getBuffer(), actualDataLen);
                return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
            }
            return 0; // Read completed with empty payload
        }
        case BLE_GATT_ACCESS_OP_WRITE_CHR: {
            // The written data might be split over a chain of mbufs: flatten it
            uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
            EmSboBuffer <uint8_t, 64> buf(len > 0 ? len : 1);
            uint16_t copied = 0;
            if (ble_hs_mbuf_to_flat(ctxt->om, buf.getBuffer(), len, &copied) != 0) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            if (!targetChr->executeWrite_(buf.getBuffer(), copied)) {
                return BLE_ATT_ERR_UNLIKELY; // Rejected by the user callback
            }
            return 0;
        }
    }
    return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
}

int EmBleServer::descriptorAccessCallback_(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt* ctxt, void* arg) {
    EmBleCharacteristic* targetChr = static_cast<EmBleCharacteristic*>(arg);
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_DSC && targetChr) {
        const char* textLabel = targetChr->getDescription();
        if (textLabel == nullptr) {
            textLabel = "";
        }
        int rc = os_mbuf_append(ctxt->om, textLabel, strlen(textLabel));
        return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
}

void EmBleServer::gattRegisterCallback_(struct ble_gatt_register_ctxt *ctxt, void *arg) {
    if (ctxt->op == BLE_GATT_REGISTER_OP_CHR) {
        // FIX: Change ctxt->chr.arg to ctxt->chr.chr_def->arg
        EmBleCharacteristic* chrObj = static_cast<EmBleCharacteristic*>(ctxt->chr.chr_def->arg);
        
        if (chrObj) {
            // Save the exact numeric reference key NimBLE created for this attribute!
            chrObj->setHandle_(ctxt->chr.val_handle);
            ESP_LOGI("EmBleServer", "Mapped characteristic '%s' to Handle ID: %d", 
                     chrObj->getDescription(), ctxt->chr.val_handle);
        }
    }
}

bool EmBleServer::sendNotification(uint16_t valHandle, const uint8_t* data, uint16_t len) {
    if (!hasConnectedClient() || valHandle == 0) {
        return false;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    if (om == nullptr) {
        ESP_LOGE("EmBleServer", "No buffer for notification packet");
        return false;
    }
    // NOTE: the mbuf is consumed (freed) by NimBLE, also on error
    int rc = ble_gatts_notify_custom(m_connHandle, valHandle, om);
    if (rc != 0) {
        ESP_LOGE("EmBleServer", "Failed to stream notification packet: %d", rc);
        return false;
    }
    return true;
}

bool EmBleServer::sendIndication(uint16_t valHandle, const uint8_t* data, uint16_t len) {
    if (!hasConnectedClient() || valHandle == 0) {
        return false;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    if (om == nullptr) {
        ESP_LOGE("EmBleServer", "No buffer for indication packet");
        return false;
    }
    // NOTE: the mbuf is consumed (freed) by NimBLE, also on error
    int rc = ble_gatts_indicate_custom(m_connHandle, valHandle, om);
    if (rc != 0) {
        ESP_LOGE("EmBleServer", "Failed to stream indication packet: %d", rc);
        return false;
    }
    return true;
}

void EmBleServer::factoryReset() {
    factoryReset_();
}

void EmBleServer::factoryReset_() {
    ESP_LOGW(TAG, "Factory Resetting. Flushing all secure client identities...");
    
    if (m_connHandle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(m_connHandle, BLE_ERR_REM_USER_CONN_TERM);
    }

    stopAdvertising_();

    ble_store_util_delete_all(BLE_STORE_OBJ_TYPE_OUR_SEC, nullptr);
    ble_store_util_delete_all(BLE_STORE_OBJ_TYPE_PEER_SEC, nullptr);
    ble_store_util_delete_all(BLE_STORE_OBJ_TYPE_CCCD, nullptr);

    ble_gap_wl_set(NULL, 0);
    startAdvertising_();
}

void EmBleServer::nimbleHostTask_(void* param) {
    nimble_port_run(); 
    nimble_port_freertos_deinit();
}

void EmBleServer::onStackSync_() {
    ble_svc_gap_device_name_set(m_rawDeviceName);
    startAdvertising_();
}

void EmBleServer::onStackReset_(int reason) {
    ESP_LOGE(TAG, "Critical Stack Reset Incident! Reason: %d", reason);
}

bool EmBleServer::updateWhitelist_() {
    ble_addr_t peers[MYNEWT_VAL(BLE_STORE_MAX_BONDS)];
    int num_peers = 0;
    int rc = ble_store_util_bonded_peers(peers, &num_peers, MYNEWT_VAL(BLE_STORE_MAX_BONDS));

    if (rc == 0 && num_peers > 0 && ble_gap_wl_set(peers, num_peers) == 0) {
        ESP_LOGI(TAG, "Hybrid Shield Activated. Loading %d Whitelist entries.", num_peers);
        return true;
    }
    ESP_LOGI(TAG, "Whitelist trace clear. Open to general connections.");
    ble_gap_wl_set(NULL, 0);
    return false;
}

void EmBleServer::startAdvertising_() {
    const bool hasBondedPeers = updateWhitelist_();

    struct ble_gap_adv_params adv_params;
    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    // Only bonded peers can connect once any exists, otherwise an empty
    // whitelist would refuse every connection (first pairing impossible)
    adv_params.filter_policy = hasBondedPeers ? BLE_HCI_ADV_FILT_CONN : BLE_HCI_ADV_FILT_NONE;

    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (uint8_t*)m_rawDeviceName;
    fields.name_len = m_deviceNameLen;
    fields.name_is_complete = 1;

    ble_gap_adv_set_fields(&fields);
    ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER, &adv_params, EmBleServer::gapEventHandler_, NULL);
    ESP_LOGI(TAG, "Hybrid active loop live.");
}

void EmBleServer::stopAdvertising_() {
    ble_gap_adv_stop();
}

int EmBleServer::gapEventHandler_(struct ble_gap_event* event, void* arg) {
    struct ble_gap_conn_desc desc;
    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                m_connHandle = event->connect.conn_handle;
                if (ble_gap_conn_find(m_connHandle, &desc) != 0 || !desc.sec_state.bonded) {
                    ESP_LOGW(TAG, "Challenging untrusted client link connection request...");
                    ble_gap_security_initiate(m_connHandle);
                }
            } else {
                startAdvertising_();
            }
            return 0;

        case BLE_GAP_EVENT_DISCONNECT:
            m_connHandle = BLE_HS_CONN_HANDLE_NONE;
            startAdvertising_();
            return 0;

        case BLE_GAP_EVENT_PASSKEY_ACTION:
            if (event->passkey.params.action == BLE_SM_IOACT_DISP) {
                struct ble_sm_io pk;
                pk.action = event->passkey.params.action;
                pk.passkey = m_passkey; 
                return ble_sm_inject_io(event->passkey.conn_handle, &pk);
            }
            return 0;

        case BLE_GAP_EVENT_ENC_CHANGE:
            if (event->enc_change.status != 0) {
                ESP_LOGE(TAG, "Encryption handshake failed. Securing server drop.");
                ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            }
            return 0;
    }
    return 0;
}
