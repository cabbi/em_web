#include "em_log.h"
#include "em_wifi.h"
#include "em_https_client.h"

#include "mbedtls/base64.h"

#ifdef EM_USE_ESP_CRT_BUNDLE
#include "esp_crt_bundle.h"
#endif

bool EmHttpsClient::init() {
    esp_http_client_config_t config = {};
    config.url = "https://localhost/"; // Fake initial one
    config.event_handler = http_event_handler_;
    config.user_data = this;
    // NOTE: 'keep_alive_enable' only drives TCP keep-alive probes. Connection reuse between
    //       requests (i.e. no new TLS handshake) is always done unless server asks to close it.
    config.keep_alive_enable = m_options.tcpKeepAlive;
    if (m_options.tcpKeepAlive) {
        config.keep_alive_idle = m_options.keepAliveIdleSec;
        config.keep_alive_interval = m_options.keepAliveIntervalSec;
        config.keep_alive_count = m_options.keepAliveCount;
    }
    config.is_async = false;
    m_isConnected = false;

    if (m_rootCA != nullptr) {
        config.cert_pem = m_rootCA;
    } else {
    #ifdef EM_USE_ESP_CRT_BUNDLE
        config.crt_bundle_attach = esp_crt_bundle_attach; 
    #endif
    }

    m_clientHandle = esp_http_client_init(&config);
    if (m_clientHandle == nullptr) {
        logError("EmHttpsClient", "Client initialization failed!");
    }

    return m_clientHandle != nullptr;
}

esp_err_t EmHttpsClient::http_event_handler_(esp_http_client_event_t *evt) {
    EmHttpsClient* instance = static_cast<EmHttpsClient*>(evt->user_data);
    if (!instance) {
        return ESP_OK;
    }        
    if (evt->event_id == HTTP_EVENT_ON_HEADER) {
        instance->m_gotAllResponse = false;
        // This fires internally DURING esp_http_client_fetch_headers()
        if (strcasecmp(evt->header_key, "Content-Transfer-Encoding") == 0) {
            if (strcasecmp(evt->header_value, "base64") == 0) {
                instance->m_isBase64 = true;
            }
        }
        else if (strcasecmp(evt->header_key, "Content-Type") == 0) {
            if (strstr(evt->header_value, "base64") != nullptr) {
                instance->m_isBase64 = true;
            }
        }
    } else        
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        instance->appendResponseData_(static_cast<const char*>(evt->data), evt->data_len);
    } else
    if (evt->event_id == HTTP_EVENT_ON_FINISH) {
        instance->m_gotAllResponse = true;
        logDebug("EmHttpsClient", "HTTP response fully received!");
    } else
    if (evt->event_id == HTTP_EVENT_ON_CONNECTED) {
        // A new TCP + TLS connection was opened (i.e. a full TLS handshake happened)
        instance->m_isConnected = true;
        logDebug("EmHttpsClient", "Connection opened (new TLS handshake)");
    } else
    if (evt->event_id == HTTP_EVENT_DISCONNECTED) {
        // NOTE: this event is dispatched also when closing after a failed connection attempt
        if (instance->m_isConnected) {
            logDebug("EmHttpsClient", "Connection closed");
        }
        instance->m_isConnected = false;
    }
    return ESP_OK;
}

void EmHttpsClient::cleanup_() {
    if (m_clientHandle != nullptr) {
        esp_http_client_cleanup(m_clientHandle);
        m_clientHandle = nullptr;
    }
}

EmHttpsRequestResult EmHttpsClient::beginRequest_(const char* endpoint, 
                                                  esp_http_client_method_t method, 
                                                  const char* payload, 
                                                  EmHttpsRequestStream& resStream) {
    resStream.m_ownsRequest = false;
    m_lastStatusCode = 0;
    if (!isInitialized() && !init()) {
        return EmHttpsRequestResult::notInitialized;
    }
    
    if (!EmWiFi::isConnected()) {
        return EmHttpsRequestResult::notConnected;
    }

    if (m_openRequest) {
        logError("EmHttpsClient", "A request is already open. Call endRequest_() before starting a new one.");
        return EmHttpsRequestResult::otherPendingRequest;
    }

    if (!m_endpointTimeout.canSend(endpoint)) {
        return EmHttpsRequestResult::floodGuardBlock;
    }

    m_resMutex.lock(); // Lock the mutex to ensure exclusive access to the response stream
    m_openRequest = true;
    // From now on the request (and the lock) is owned by this stream: released by 'endRequest_'
    resStream.m_ownsRequest = true;
    // NOTE: streamed data is read by the stream, it MUST NOT be copied into a (stale) 
    //       response buffer of a previous 'executeRequest_' call
    m_resBuf = nullptr;
    m_resBufSize = 0;
    m_resBufCurrentPos = 0;

    // The body is written below via 'esp_http_client_write': drop any post field of a previous
    // request (its pointer is no more valid) and old headers (Content-Length is set by the client)
    esp_http_client_set_post_field(m_clientHandle, nullptr, 0);
    esp_http_client_delete_header(m_clientHandle, "Content-Type");
    esp_http_client_delete_header(m_clientHandle, "Content-Length");

    esp_http_client_set_url(m_clientHandle, endpoint);
    esp_http_client_set_method(m_clientHandle, method);
    
    // Reset the base64 flag for each new request. This flag will be set eventually
    // during the headers fetching (i.e 'esp_http_client_fetch_headers')
    m_isBase64 = false;
    
    int payloadLen = (payload != nullptr) ? strlen(payload) : 0;
    if (payloadLen > 0) {
        esp_http_client_set_header(m_clientHandle, "Content-Type", "application/json"); 
    }

    esp_err_t err = esp_http_client_open(m_clientHandle, payloadLen);
    if (err != ESP_OK) {
        logError<80>("EmHttpsClient", "Connection failed: %s", esp_err_to_name(err));
        // Reset the client state (i.e. next request opens a fresh connection)
        endRequest_(resStream);
        return EmHttpsRequestResult::failed;
    }

    if (payloadLen > 0) {
        if (esp_http_client_write(m_clientHandle, payload, payloadLen) < 0) {
            endRequest_(resStream);
            return EmHttpsRequestResult::failed;
        }
    }

    // Fetch headers to prepare for reading the response. 
    int64_t header_res = esp_http_client_fetch_headers(m_clientHandle); 
    if (header_res < 0) {
        endRequest_(resStream);
        return EmHttpsRequestResult::failed;
    }
    
    int status_code = esp_http_client_get_status_code(m_clientHandle);
    m_lastStatusCode = status_code;
    int64_t response_size = esp_http_client_get_content_length(m_clientHandle);
    if (esp_http_client_is_chunked_response(m_clientHandle) || response_size > INT32_MAX) {
        response_size = -1; // Unknown length
    }

    // Hand over the live, open connection pointers directly to the stream object
    resStream.attach_(m_clientHandle, status_code, static_cast<int>(response_size), m_isBase64);
    
    if (status_code >= 200 && status_code < 300) {
        return EmHttpsRequestResult::success;
    }
    // NOTE: the request stays open (owned by the stream) until the stream ends
    return EmHttpsRequestResult::failed;
}

// Separate cleanup routine once the caller finishes reading
void EmHttpsClient::endRequest_(EmHttpsRequestStream& resStream) {
    // Only the stream owning the open request can end it (and release the lock it holds)
    if (!resStream.m_ownsRequest) {
        return;
    }
    resStream.m_ownsRequest = false;
    resStream.m_espClient = nullptr;
    resStream.m_isEof = true;
    esp_http_client_close(m_clientHandle); 
    m_openRequest = false;
    m_resMutex.unlock(); 
}

EmHttpsRequestResult EmHttpsClient::executeRequest_(const char* endpoint, 
                                    esp_http_client_method_t method, 
                                    const char* payload, 
                                    char* response, 
                                    size_t responseSize,
                                    bool isJsonRequest,
                                    bool& gotAllResponse) {
    gotAllResponse = false;
    m_lastStatusCode = 0;
    if (response != nullptr && responseSize > 0) {
        response[0] = 0; // No (old) content if the response has no body
    }

    if (!isInitialized() && !init()) {
        logError<50>("EmHttpsClient", "Client did not initialize correctly!");
        return EmHttpsRequestResult::notInitialized;
    }                

    if (!EmWiFi::isConnected()) {
        // Drop any kept-alive connection: its socket is dead after a WiFi loss
        EmMutexLock lock(m_resMutex);
        esp_http_client_close(m_clientHandle);
        return EmHttpsRequestResult::notConnected;
    }

    if (!m_endpointTimeout.canSend(endpoint)) {
        return EmHttpsRequestResult::floodGuardBlock;
    }

    logDebug<200>("EmHttpsClient", "Executing HTTP request: %s", payload);

    EmMutexLock lock(m_resMutex);
    m_resBuf = response; 
    m_resBufSize = (response != nullptr) ? responseSize : 0;
    m_resBufCurrentPos = 0;
    m_gotAllResponse = false;

    // Prepare new request
    esp_http_client_set_url(m_clientHandle, endpoint);
    esp_http_client_set_method(m_clientHandle, method);

    // NOTE: 'Content-Length' is set by the client itself (from the post field length).
    //       The post field (i.e. a pointer to 'payload') MUST always be set: the client keeps
    //       it for the next requests, so a previous (no more valid) payload would be sent again.
    if ((method == HTTP_METHOD_POST || method == HTTP_METHOD_PUT) && payload != nullptr) {
        if (isJsonRequest) {
            esp_http_client_set_header(m_clientHandle, "Content-Type", "application/json");
        } else {
            esp_http_client_delete_header(m_clientHandle, "Content-Type");
        }
        esp_http_client_set_post_field(m_clientHandle, payload, static_cast<int>(strlen(payload)));
    } else {
        // Also removes the 'Content-Type' header
        esp_http_client_set_post_field(m_clientHandle, nullptr, 0);
    }

    // If the domain matches the last call, this will skip the TLS handshake completely!
    // NOTE: sampled after 'esp_http_client_set_url' since a host change closes the connection.
    const bool reusedConnection = m_isConnected;
    logDebug<100>("EmHttpsClient", "Sending request on %s connection",
                  reusedConnection ? "reused" : "new");
    esp_err_t err = esp_http_client_perform(m_clientHandle);

    if (err != ESP_OK && reusedConnection && m_options.retryOnFreshConnection) {
        // The kept connection was probably dead (server idle close, NAT timeout, WiFi reconnection...)
        logWarning<50>("EmHttpsClient", "Reused connection failed (%s): retrying on a fresh one",
                       esp_err_to_name(err));
        esp_http_client_close(m_clientHandle);
        m_resBufCurrentPos = 0;
        if (m_resBuf && m_resBufSize > 0) {
            m_resBuf[0] = 0;
        }
        m_gotAllResponse = false;
        err = esp_http_client_perform(m_clientHandle);
    }

    bool success = false;
    if (err == ESP_OK) {
        int status_code = esp_http_client_get_status_code(m_clientHandle);
        m_lastStatusCode = status_code;
        if (status_code >= 200 && status_code < 300) {
            success = true;
            logDebug("EmHttpsClient", "HTTP request SUCCEED!");
        } else {
            logError<50>("EmHttpsClient", "HTTP error code: %d", status_code);
        }
        if (!m_gotAllResponse) {
            // Unread response bytes would corrupt the next response on this connection
            esp_http_client_close(m_clientHandle);
        }
    } else {
        logError<50>("EmHttpsClient", "Connection failed: %s", esp_err_to_name(err));
        // After a failed perform the handle may be left mid-request (e.g. HTTP_STATE_REQ_COMPLETE_DATA)
        // on a dead socket, and every following perform would fail without sending anything.
        // Closing resets the state to HTTP_STATE_INIT so the next request opens a fresh connection.
        esp_http_client_close(m_clientHandle);
    }

    gotAllResponse = m_gotAllResponse;
    // The caller buffer is valid only during this call: never write into it again
    // (e.g. a later streamed request would dispatch HTTP_EVENT_ON_DATA as well)
    m_resBuf = nullptr;
    m_resBufSize = 0;
    m_resBufCurrentPos = 0;
    // The payload is valid only during this call as well
    esp_http_client_set_post_field(m_clientHandle, nullptr, 0);
    return success ? EmHttpsRequestResult::success : EmHttpsRequestResult::failed;
}

int EmHttpsRequestStream::available() {
    if (m_isEof || m_espClient == nullptr) {
        return 0;
    }
    if (m_availableBytes > 0) {
        return m_availableBytes; 
    }
    if (m_peekedByte != -1 || (m_isBase64 && m_b64CachePos < m_b64CacheLen)) {
        return 1;
    }
    // Unknown length (e.g. chunked): more data might come until EOF is reached
    return (m_availableBytes < 0) ? 1 : 0;
}

int EmHttpsRequestStream::peek() {
    if (m_isEof || m_espClient == nullptr) {
        return -1;
    }

    // If a standard single-byte peek cache already holds data, return it immediately
    if (m_peekedByte != -1) {
        return m_peekedByte;
    }

    // Handle Base64 Peek Logic
    if (m_isBase64) {
        // If there are already decoded bytes waiting in our internal block cache, peek the next one
        if (m_b64CachePos < m_b64CacheLen) {
            return m_b64Cache[m_b64CachePos];
        }

        // The block cache is empty. We must fetch and decode the next 4-char text block from the network
        char textBlock[4];
        size_t charsRead = 0;

        while (charsRead < 4) {
            char c;
            int res = esp_http_client_read(m_espClient, &c, 1);
            if (res > 0) {
                // Skip incoming HTTP stream layout symbols / whitespaces
                if (c == '\r' || c == '\n' || c == ' ') continue; 
                textBlock[charsRead++] = c;
            } else {
                m_isEof = true;
                break;
            }
        }

        if (charsRead == 4) {
            size_t outLen = 0;
            // Decode the 4 text characters into our internal cache
            int ret = mbedtls_base64_decode(m_b64Cache, sizeof(m_b64Cache), &outLen, 
                                            (const uint8_t*)textBlock, 4);
            if (ret == 0) {
                m_b64CacheLen = outLen;
                m_b64CachePos = 0;
                
                // Return the very first decoded byte of this freshly filled block cache
                if (m_b64CacheLen > 0) {
                    return m_b64Cache[m_b64CachePos];
                }
            } else {
                m_isEof = true;
            }
        }
        return -1; // Hit EOF or corrupted Base64 formatting data
    } else {
        // Raw binary: the peeked byte is cached so the next read() or peek() returns it
        uint8_t b;
        int res = esp_http_client_read(m_espClient, (char*)&b, 1);
        if (res <= 0) {
            m_isEof = true;
            return -1;
        }
        m_peekedByte = b;
        return m_peekedByte;
    }
}

int EmHttpsRequestStream::read() {
    uint8_t buffer;
    size_t bytesRead = read(&buffer, 1);
    if (bytesRead == 1) {
        return buffer;
    }   
    return -1; // EOF or error
}

size_t EmHttpsRequestStream::read(uint8_t* buffer, size_t length) {
    if (buffer == nullptr || length == 0 || m_espClient == nullptr) {
        return 0;
    }

    size_t totalBytesWrittenToCaller = 0;

    // Empty single-byte peek cache first (i.e. even if EOF was reached after peeking)
    if (m_peekedByte != -1) {
        buffer[totalBytesWrittenToCaller] = (uint8_t)m_peekedByte;
        m_peekedByte = -1;
        totalBytesWrittenToCaller++;
        length--;
    }

    if (m_isBase64) {
        while (length > 0) {
            // Drain leftovers from internal cache
            if (m_b64CachePos < m_b64CacheLen) {
                buffer[totalBytesWrittenToCaller] = m_b64Cache[m_b64CachePos++];
                totalBytesWrittenToCaller++;
                length--;
                continue; 
            }
            if (m_isEof) {
                break;
            }

            // Fetch a complete 4-char text block
            char textBlock[4];
            size_t charsRead = 0;
            
            while (charsRead < 4) {
                char c;
                int res = esp_http_client_read(m_espClient, &c, 1);
                if (res > 0) {
                    if (c == '\r' || c == '\n' || c == ' ') continue; 
                    textBlock[charsRead++] = c;
                } else {
                    m_isEof = true;
                    break;
                }
            }

            if (charsRead == 4) {
                size_t outLen = 0;
                int ret = mbedtls_base64_decode(m_b64Cache, sizeof(m_b64Cache), &outLen, 
                                                (const uint8_t*)textBlock, 4);
                if (ret == 0) {
                    m_b64CacheLen = outLen;
                    m_b64CachePos = 0;
                } else {
                    m_isEof = true;
                }
            }
        }
    } 
    else if (length > 0 && !m_isEof) { // Raw bytes (no base 64 encoding!)
        int res = esp_http_client_read(m_espClient, (char*)(buffer + totalBytesWrittenToCaller), length);
        if (res > 0) {
            totalBytesWrittenToCaller += res;
        } else {
            m_isEof = true;
        }
    }

    // Remaining bytes (only if the length is known, i.e. not negative)
    if (m_availableBytes > 0) {
        m_availableBytes = (m_availableBytes >= (int)totalBytesWrittenToCaller) ?
                            m_availableBytes - (int)totalBytesWrittenToCaller : 0;
    }
    return totalBytesWrittenToCaller;
}
