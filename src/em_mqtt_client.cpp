#include "em_log.h"
#include "em_mqtt_client.h"

bool EmMqttClient::init(const char* endpoint,
                        uint16_t port,
                        EmMqttOnStatusChangedCallback statusChangedCallback, 
                        const char* root_ca, 
                        const char* client_cert, 
                        const char* client_key,
                        int keepaliveSec) {
    if (m_client.load() != nullptr) {
        // A second running client (same client id) would make the broker drop both connections
        logWarning("EmMqttClient", "MQTT client already initialized (call close first)");
        return false;
    }
    m_statusChangedCallback = statusChangedCallback;

    esp_mqtt_client_config_t mqtt_cfg = {};
    mqtt_cfg.broker.address.uri = endpoint;
    mqtt_cfg.broker.address.port = port;
    mqtt_cfg.session.keepalive = keepaliveSec;

    if (root_ca != nullptr) {
        mqtt_cfg.broker.verification.certificate = root_ca;
    }
    if (client_cert != nullptr && client_key != nullptr) {
        mqtt_cfg.credentials.authentication.certificate = client_cert;
        mqtt_cfg.credentials.authentication.key = client_key;
    }

    m_client.store(esp_mqtt_client_init(&mqtt_cfg));
    if (m_client.load() == nullptr) {
        logError("EmMqttClient", "Failed to init MQTT client");
        return false;
    }

    if (esp_mqtt_client_register_event(m_client.load(), 
                                       MQTT_EVENT_ANY, 
                                       &EmMqttClient::mqttEventHandler_, 
                                       this) != ESP_OK) {
        esp_mqtt_client_destroy(m_client.load());
        m_client.store(nullptr);
        logError("EmMqttClient", "Failed to register MQTT event handler");
        return false;
    }

    if (esp_mqtt_client_start(m_client.load()) != ESP_OK) {
        esp_mqtt_client_destroy(m_client.load());
        m_client.store(nullptr);
        logError("EmMqttClient", "Failed to start MQTT client");
        return false;
    }
    logInfo("EmMqttClient", "MQTT client started successfully");
    return true;
}

bool EmMqttClient::close(bool removeAllSubscriptions) {
    // First lets remove subscriptions if requested
    if (removeAllSubscriptions) {
        unsubscribeAll();
    }

    // Client initialized?
    if (m_client.load() == nullptr) {
        return false;
    }

    // Detach the handle first (i.e. new publish/subscribe calls see a closed client), 
    // then stop and free it
    esp_mqtt_client_handle_t client = m_client.exchange(nullptr);
    m_connected.store(false);
    if (client == nullptr) {
        return false;
    }
    esp_mqtt_client_stop(client);
    esp_mqtt_client_destroy(client);
    return true;
}

EmMqttPublishResult EmMqttClient::publish(const char* topic, const char* payload, int qos) const {
    if (m_client.load() == nullptr) {
        return EmMqttPublishResult::notInitialized;
    }
    if (!m_connected.load()) {
        return EmMqttPublishResult::notConnected;
    }
    if (!m_endpointTimeout.canSend(topic)) {
        return EmMqttPublishResult::floodGuardBlock;
    }
    if (esp_mqtt_client_publish(m_client.load(), topic, payload, 0, qos, 0) < 0) {
        return EmMqttPublishResult::failed;
    }
    return EmMqttPublishResult::success;
}

bool EmMqttClient::isConnected() const {
    return m_connected.load();
}

void EmMqttClient::subscribe(void* userData, 
                             const char* topic, 
                             EmMqttOnMsgCallback msgCallback, 
                             int qos) {
    esp_mqtt_client_handle_t client = nullptr;
    bool shouldSubscribe = false;
    {
        EmMutexLock lock(m_subscriptionMutex);
        auto sub = std::make_shared<Subscription_>();
        sub->userData = userData;
        sub->topicFilter.set(topic);
        sub->callback = msgCallback;
        sub->qos = qos;
        m_subscriptions.push_back(sub);
        client = m_client.load();
        shouldSubscribe = m_connected.load() && (client != nullptr);
    }
    // Subscribe the topic if connected, if not it will do once connection is established
    // NOTE: subscription is performed outside m_subscriptionMutex to avoid AB-BA lock inversion with esp-mqtt
    if (shouldSubscribe) {
        esp_mqtt_client_subscribe(client, topic, qos);
    }    
}

bool EmMqttClient::unsubscribe(const char* topic) {
    bool found = false;
    esp_mqtt_client_handle_t client = nullptr;
    bool shouldUnsubscribe = false;
    {
        EmMutexLock lock(m_subscriptionMutex);
        for (int i = static_cast<int>(m_subscriptions.size()) - 1; i >= 0; --i) {
            if (m_subscriptions[i]->topicFilter.equals(topic)) {
                m_subscriptions.erase(m_subscriptions.begin() + i);
                found = true;
            }
        }
        client = m_client.load();
        shouldUnsubscribe = m_connected.load() && (client != nullptr);
    }
    // NOTE: unsubscription is performed outside m_subscriptionMutex to avoid AB-BA lock inversion with esp-mqtt
    if (shouldUnsubscribe) {
        int msg_id = esp_mqtt_client_unsubscribe(client, topic);
        return (msg_id >= 0);
    }
    return found;
}

void EmMqttClient::unsubscribeAll() {
    std::vector<std::string> topics;
    esp_mqtt_client_handle_t client = nullptr;
    bool shouldUnsubscribe = false;
    {
        EmMutexLock lock(m_subscriptionMutex);
        client = m_client.load();
        shouldUnsubscribe = m_connected.load() && (client != nullptr);
        if (shouldUnsubscribe) {
            topics.reserve(m_subscriptions.size());
        }
        for (const auto& sub : m_subscriptions) {
            if (shouldUnsubscribe) {
                topics.emplace_back(sub->topicFilter.c_str());
            }
        }
        m_subscriptions.clear();
    }
    // NOTE: unsubscription is performed outside m_subscriptionMutex to avoid AB-BA lock inversion with esp-mqtt
    if (shouldUnsubscribe) {
        for (const auto& topic : topics) {
            esp_mqtt_client_unsubscribe(client, topic.c_str());
        }
    }
}

void EmMqttClient::onConnect_() {
    logInfo("EmMqttClient", "Connected to Broker. Auto-resubscribing...");
    std::vector<std::pair<std::string, int>> subsToRestore;
    esp_mqtt_client_handle_t client = nullptr;
    EmMqttOnStatusChangedCallback statusCb = nullptr;
    {
        EmMutexLock lock(m_subscriptionMutex);
        m_connected.store(true);
        client = m_client.load();
        statusCb = m_statusChangedCallback;
        subsToRestore.reserve(m_subscriptions.size());
        for (const auto& sub : m_subscriptions) {
            subsToRestore.emplace_back(sub->topicFilter.c_str(), sub->qos);
        }
    }
    // NOTE: subscription is performed outside m_subscriptionMutex to avoid AB-BA lock inversion with esp-mqtt
    if (client != nullptr) {
        for (const auto& sub : subsToRestore) {
            esp_mqtt_client_subscribe(client, sub.first.c_str(), sub.second);
        }
    }
    if (statusCb != nullptr) {
        statusCb(*this, true);
    }    
}

void EmMqttClient::onDisconnect_() {
    m_connected.store(false);
    logWarning("EmMqttClient", "Disconnected from broker.");
    if (m_statusChangedCallback != nullptr) {
        m_statusChangedCallback(*this, false);
    }
}

bool EmMqttClient::matchTopic_(const char* filter, const char* topic) const {
    // Valid input?
    if (filter == nullptr || topic == nullptr) {
        return false;
    }

    while (*filter) {
        // Case 1: Handle multi-level wildcard '#'
        if (*filter == '#') {
            // According to MQTT spec, '#' must be the absolute last character in the filter
            return (*(filter + 1) == '\0');
        }

        // Case 2: Handle single-level wildcard '+'
        if (*filter == '+') {
            // Consume characters from the topic until we hit a level separator '/' or end of string
            while (*topic && *topic != '/') {
                topic++;
            }
            filter++;
            // Continue the main loop to validate the character right after '+' (usually '/')
            continue; 
        }

        // Case 3: Regular character mismatch handling
        if (*filter != *topic) {
            // Special MQTT Edge Case: Filter "sport/#" must match the topic "sport"
            if (*filter == '/' && *(filter + 1) == '#' && *(filter + 2) == '\0' && *topic == '\0') {
                return true;
            }
            return false;
        }
        // Next character in both filter and topic must match
        filter++;
        topic++;
    }

    // Both filter and topic strings must reach their end simultaneously for a perfect match
    return (*filter == '\0' && *topic == '\0');
}



void EmMqttClient::onMessage_(const EmStringBase& topic, 
                              const char* payload, 
                              size_t payloadLen,
                              EmMqttPayloadBufferStatus payloadBufferStatus) {
    // NOTE: the copy holds a reference on each subscription (see 'm_subscriptions')
    std::vector<std::shared_ptr<Subscription_>> tempSubs;
    
    {
        EmMutexLock lock(m_subscriptionMutex);
        tempSubs = m_subscriptions; 
    }

    for (const auto& sub : tempSubs) {
        if (matchTopic_(sub->topicFilter.c_str(), topic.c_str())) {
            if (sub->callback != nullptr) {
                sub->callback(sub->userData, topic, payload, payloadLen, payloadBufferStatus);
            }
        }
    }
}

void EmMqttClient::mqttEventHandler_(void* handler_args, esp_event_base_t base, int32_t event_id, void* event_data) {
    auto* self = static_cast<EmMqttClient*>(handler_args);
    auto* event = static_cast<esp_mqtt_event_handle_t>(event_data);

    switch (static_cast<esp_mqtt_event_id_t>(event_id)) {
        case MQTT_EVENT_CONNECTED:
            self->onConnect_();
            break;
        case MQTT_EVENT_DISCONNECTED:
            self->onDisconnect_();
            break;
        case MQTT_EVENT_DATA: {
            // First message data for a topic, initialize the current topic and clear the payload
            if (event->current_data_offset == 0) {
                // NOTE: only the first part of a multi-part message has the topic
                if (event->topic_len > 0) {
                    if (static_cast<size_t>(event->topic_len) > self->m_currentTopic.capacity()) {
                        logWarning<100>("EmMqttClient", "Topic truncated (%d chars)", event->topic_len);
                    }
                    self->m_currentTopic.set(event->topic, event->topic_len);
                }
                self->m_currentPayloadLen = 0;
                // Always a null terminated payload, even if empty (i.e. never the previous message)
                if (self->m_payloadBuffer != nullptr) {
                    self->m_payloadBuffer[0] = '\0';
                }
            }
            // Merge payload data with the topic message (i.e. multi-part handling)
            size_t dataToCopy = event->data_len;
            size_t newPayloadLen = self->m_currentPayloadLen + event->data_len;
            if (newPayloadLen > self->m_payloadBufferCapacity) {
                // Log once buffer overflow
                if (self->m_currentPayloadLen <= self->m_payloadBufferCapacity) {
                    logError<100>("EmMqttClient", "Payload buffer overflow for topic: %s", self->m_currentTopic.c_str());
                }
                // Truncate payload to fit buffer
				if (self->m_payloadBufferCapacity > self->m_currentPayloadLen) {
					dataToCopy = self->m_payloadBufferCapacity - self->m_currentPayloadLen;
				} else {
					dataToCopy = 0;
				}
            }
            // Copy the new payload block if there is space in the buffer
            if (dataToCopy > 0) {
                memcpy(self->m_payloadBuffer + self->m_currentPayloadLen, event->data, dataToCopy);
                // Set a null termination at the end of the payload buffer
                self->m_payloadBuffer[self->m_currentPayloadLen + dataToCopy] = '\0';
            }
            self->m_currentPayloadLen = newPayloadLen;
            // All message received?
            if (event->current_data_offset + event->data_len >= event->total_data_len) {
                // Compute the buffer status for the callback
                EmMqttPayloadBufferStatus payloadBufferStatus = EmMqttPayloadBufferStatus::notFull;
                if (self->m_currentPayloadLen == self->m_payloadBufferCapacity) {
                    payloadBufferStatus = EmMqttPayloadBufferStatus::full;
                } else if (self->m_currentPayloadLen > self->m_payloadBufferCapacity) {
                    payloadBufferStatus = EmMqttPayloadBufferStatus::overflow;
                }
                // Call the user callback with the complete message
                self->onMessage_(self->m_currentTopic, 
                                 self->m_payloadBuffer, 
                                 self->m_currentPayloadLen,
                                 payloadBufferStatus);
            }
        } break;
        default:
            break;
    }
}
