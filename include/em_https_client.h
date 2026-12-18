#ifndef __HTTPS_CLIENT_H
#define __HTTPS_CLIENT_H

#include <esp_http_client.h>

#include "em_defs.h"
#include "em_string.h"
#include "em_stream.h"
#include "em_threading.h"
#include "em_json_writer.h"
#include "em_optional.h"
#include "em_flood_guard.h"

// NOTE:
// To reduce flash memory consumption we disable by default the use of the ESP32 internal certificate bundle.
// If you want to use it, define EM_USE_ESP_CRT_BUNDLE in your project build flags.

// The stream class used to make a request and get streamed data from the server. 
// This is useful for large responses that don't fit in memory and supports Base64 encoded data.
class EmHttpsRequestStream;

enum class EmHttpsRequestResult : uint8_t {
    success = 0,         // Request succeeded
    failed,              // Request failed
    notInitialized,      // The client was not initialized
    notConnected,        // The client is not connected
    otherPendingRequest, // The client is busy with a pending request
    floodGuardBlock,     // Request to endpoint happened to soon (i.e. endpoint cooldown period did not expire) 
};

// How the client handles the connection kept open between requests (HTTP/1.1 reuse avoids
// a new TLS handshake, ~4-6 KB, on each request). A kept connection can silently die
// (server idle close, NAT timeout, WiFi reconnection): these options decide how to cope with it.
//
// The two strategies are independent and can be combined (default: both enabled):
//  - 'tcpKeepAlive': TCP probes detect a dead connection while idle and keep NAT mappings
//    (router, mobile carrier) alive. A probe (+ ACK, ~100 bytes) is sent only after
//    'keepAliveIdleSec' WITHOUT any traffic; any request restarts the idle timer, so posting
//    more often than 'keepAliveIdleSec' costs no probe at all. On a fully idle open connection
//    the cost is ~100 bytes per 'keepAliveIdleSec' (120s -> ~2 MB/month worst case).
//    'keepAliveIntervalSec' only applies between UNANSWERED probes: a dead connection is
//    dropped after about idle + interval * count seconds (120 + 15*3 = 165s by default).
//    The idle default (120s) is below the shortest NAT timeouts seen on mobile carriers (~240s)
//    and below AWS fixed idle timeouts (350s).
//    NOTE: avoid very small idle values (ESP-IDF default is 5s -> ~40 MB/month!).
//    NOTE: probes carry no payload: some servers/load balancers close idle connections anyway.
//          In that case the connection is simply re-opened on next request.
//  - 'retryOnFreshConnection': no data while idle. If a request fails on a reused connection,
//    the connection is closed and the request is sent once more on a fresh one. Still useful
//    with keep-alive (e.g. server closing the connection just as the request is sent).
//    NOTE: if the server processed the first attempt but its response got lost (e.g. timeout),
//          the request is received twice: disable it for requests that do not tolerate duplicates.
//
// Example (data-limited plan, rare requests): EmHttpsConnectionOptions{.tcpKeepAlive = false}
struct EmHttpsConnectionOptions {
    bool tcpKeepAlive = true;          // Send TCP keep-alive probes on idle connection
    uint16_t keepAliveIdleSec = 120;   // Seconds without traffic before sending a probe
    uint16_t keepAliveIntervalSec = 15;// Seconds between unanswered probes
    uint8_t keepAliveCount = 3;        // Unanswered probes before dropping the connection
    bool retryOnFreshConnection = true;// Retry once on a fresh connection if a reused one fails
};

// The EmHttpsClient class provides a simple interface for making HTTPS requests to a server.
// User can set an endpoint "flood guard"" to avoid publishing too many times (e.g. application bug)
class EmHttpsClient {
    friend class EmHttpsRequestStream;
public:
    // Constructor for the Https Client.
    // 'root_ca' is an optional PEM format Root CA certificate string.
    // Defaults to nullptr, which triggers the internal hardware certificate bundle
    // if EM_USE_ESP_CRT_BUNDLE is defined.
    // 'connectionOptions' defines how kept-alive connections are handled (see EmHttpsConnectionOptions).
    EmHttpsClient(const char* rootCA = nullptr,
                  EmFloodGuard& endpointTimeout = noFloodGuard,
                  const EmHttpsConnectionOptions& connectionOptions = EmHttpsConnectionOptions())
     : m_clientHandle(nullptr),
       m_rootCA(rootCA),
       m_resBuf(nullptr),   // response buffer is set on request call, a mutex is used
       m_resBufSize(0),     // to protect the response buffer from concurrent access
       m_resBufCurrentPos(0),
       m_openRequest(false),
       m_gotAllResponse(false),
       m_isBase64(false),
       m_isConnected(false),
       m_endpointTimeout(endpointTimeout),
       m_options(connectionOptions) {}
    
    virtual ~EmHttpsClient() {
        cleanup_();
    }

    // Rule of Five: Delete copy/move to prevent double instances sharing resources
    EmHttpsClient(const EmHttpsClient&) = delete;
    EmHttpsClient& operator=(const EmHttpsClient&) = delete;
    EmHttpsClient(EmHttpsClient&&) = delete;
    EmHttpsClient& operator=(EmHttpsClient&&) = delete;

    bool init();

    bool isInitialized() const {
        return m_clientHandle != nullptr;
    }

    EmHttpsRequestResult postJson(const char* endpoint,
                                  const char* cmd,
                                  const char* params) {
        bool gotAllResponse = false;
        return postJson(endpoint, cmd, params, nullptr, 0, gotAllResponse);
    }

    EmHttpsRequestResult postJson(const char* endpoint,
                                  const char* cmd,
                                  const char* params,
                                  EmStringBase& response,
                                  bool& gotAllResponse) {
        // NOTE: the response buffer size includes the null termination
        return postJson(endpoint, cmd, params, response.buffer(), response.capacity()+1, gotAllResponse);
    }

    EmHttpsRequestResult postJson(const char* endpoint,
                                  const char* cmd,
                                  const char* params,
                                  char* response,
                                  size_t responseSize,
                                  bool& gotAllResponse) {
        gotAllResponse = false;
        EmStringXL request;
        EmJsonWriter reqWriter(request);
        reqWriter.beginObject();
        reqWriter.addString("cmd", cmd);
        reqWriter.addObject("params", params);
		reqWriter.finalize();
        if (reqWriter.hasError()) {
            // Do not send a truncated (i.e. invalid) json request
            logError<80>("EmHttpsClient", "Request too long for '%s' command", cmd != nullptr ? cmd : "");
            return EmHttpsRequestResult::failed;
        }
        return postJson(endpoint, request.c_str(), response, responseSize, gotAllResponse);
    }

    EmHttpsRequestResult postJson(const char* endpoint, const char* jsonPayload, EmStringBase& response, bool& gotAllResponse) {
        return executeRequest_(endpoint, HTTP_METHOD_POST, jsonPayload, response.buffer(), response.capacity()+1, true, gotAllResponse);
    }
    EmHttpsRequestResult postJson(const char* endpoint, const char* jsonPayload, char* response, size_t responseSize, bool& gotAllResponse) {
        return executeRequest_(endpoint, HTTP_METHOD_POST, jsonPayload, response, responseSize, true, gotAllResponse);
    }

    EmHttpsRequestResult get(const char* endpoint, EmStringBase& response, bool& gotAllResponse) {
        return executeRequest_(endpoint, HTTP_METHOD_GET, nullptr, response.buffer(), response.capacity()+1, false, gotAllResponse);
    }
    EmHttpsRequestResult get(const char* endpoint, char* response, size_t responseSize, bool& gotAllResponse) {
        return executeRequest_(endpoint, HTTP_METHOD_GET, nullptr, response, responseSize, false, gotAllResponse);
    }

    // HTTP status code of the last request (e.g. 200, 404, 503), 0 if no HTTP response was
    // received (not connected, flood guard block, connection/transport failure...).
    // Useful to tell permanent failures (4xx: resending the same request is useless) from
    // transient ones (no response, 5xx).
    // NOTE: with a client shared between tasks, read it under the same lock used to send.
    int getLastStatusCode() const { return m_lastStatusCode; }

protected:
    static esp_err_t http_event_handler_(esp_http_client_event_t *evt);
    void cleanup_();
    EmHttpsRequestResult executeRequest_(const char* endpoint, 
                                         esp_http_client_method_t method, 
                                         const char* payload, 
                                         char* response, 
                                         size_t responseSize,
                                         bool isJsonRequest,
                                         bool& gotAllResponse);

    void appendResponseData_(const char* data, size_t len) {
        if (m_resBuf && m_resBufSize > 0) {
            size_t spaceLeft = m_resBufSize - m_resBufCurrentPos - 1; // -1 for null terminator
            size_t toCopy = (len < spaceLeft) ? len : spaceLeft;
            if (toCopy > 0) {
                memcpy(&m_resBuf[m_resBufCurrentPos], data, toCopy);
                m_resBufCurrentPos += toCopy;
                m_resBuf[m_resBufCurrentPos] = 0; // Null terminating string (useless for binaries)
            }
            logDebug<100>("EmHttpsClient", "...incoming data - len=%zu - spaceLeft=%zu]", len, spaceLeft);
        }
    }

    // Streamed requests using EmHttpsRequestStream
    EmHttpsRequestResult beginPostRequest_(const char* endpoint, 
                                           const char* payload, 
                                           EmHttpsRequestStream& resStream) {
        return beginRequest_(endpoint, HTTP_METHOD_POST, payload, resStream);
    }

    EmHttpsRequestResult beginGetRequest_(const char* endpoint, 
                                          const char* payload, 
                                          EmHttpsRequestStream& resStream) {
        return beginRequest_(endpoint, HTTP_METHOD_GET, payload, resStream);
    }

    EmHttpsRequestResult beginRequest_(const char* endpoint, 
                                       esp_http_client_method_t method, 
                                       const char* payload, 
                                       EmHttpsRequestStream& resStream);

    // Ends the request opened by 'resStream' (nothing done if the stream does not own an open request)
    void endRequest_(EmHttpsRequestStream& resStream);

private:
    esp_http_client_handle_t m_clientHandle;
    const char* m_rootCA;
    EmMutex m_resMutex;
    char* m_resBuf;
    size_t m_resBufSize;
    size_t m_resBufCurrentPos;
    ts_bool m_openRequest;
    ts_bool m_gotAllResponse;
    ts_bool m_isBase64;
    ts_bool m_isConnected; // A connection is open (tracked via HTTP_EVENT_ON_CONNECTED/DISCONNECTED)
    EmFloodGuard& m_endpointTimeout;
    const EmHttpsConnectionOptions m_options;
    ts_int32 m_lastStatusCode = 0; // HTTP status of the last request (0: no HTTP response)
};

// A helper class to manage the lifecycle of a streamed request.
// This class is used to make a request and read the response in a streaming manner, 
// which is useful for large responses that don't fit in memory.
// This class automatically supports Base64 encoded responses and decodes them on-the-fly.
class EmHttpsRequestStream: public EmStreamRx {
    friend class EmHttpsClient;
public:
    EmHttpsRequestStream(EmHttpsClient& client,
                         const char* endpoint, 
                         esp_http_client_method_t method, 
                         const char* payload)
        : m_httpsClient(client) {
        m_isValid = m_httpsClient.beginRequest_(endpoint, method, payload, *this) == EmHttpsRequestResult::success;
    }
        
    ~EmHttpsRequestStream() {
        end();
    }

    // A copy would end the same request twice
    EmHttpsRequestStream(const EmHttpsRequestStream&) = delete;
    EmHttpsRequestStream& operator=(const EmHttpsRequestStream&) = delete;

    void end() {
        m_httpsClient.endRequest_(*this);
    }

    // Checks if the request was successfully initiated and the stream is valid for reading.
    bool isValid() const { return m_isValid; }

    int getStatusCode() const { return m_statusCode; }
    // The (decoded) content length or -1 if unknown (e.g. chunked or Base64 encoded response)
    int getContentLength() const { return m_contentLength; }

    // Stream reading methods implementation 
    virtual int available() override;
    virtual int peek() override;
    virtual int read() override;
    virtual size_t read(uint8_t* buffer, size_t length) override;

private:
    void attach_(esp_http_client_handle_t client, int statusCode, int contentLength, bool isBase64) {
        m_espClient = client;
        m_statusCode = statusCode;
        m_isBase64 = isBase64;
        m_isEof = false;
        m_peekedByte = -1;
        m_b64CacheLen = 0;
        m_b64CachePos = 0;
        if (isBase64) {
            // The exact decoded length is unknown (padding, line breaks): report it as unknown
            // and use the (upper bound) estimate only for 'available'.
            m_contentLength = -1;
            m_availableBytes = (contentLength > 0) ? (contentLength / 4) * 3 : -1;
        } else {
            m_contentLength = (contentLength >= 0) ? contentLength : -1;
            m_availableBytes = m_contentLength;
        }
    }

    // Member vars
    EmHttpsClient& m_httpsClient;
    esp_http_client_handle_t m_espClient = nullptr;
    int m_statusCode = 0;
    int m_contentLength = 0;
    bool m_isEof = false;
    int m_peekedByte = -1; 
    int m_availableBytes = 0; 
    bool m_isBase64 = false;
    bool m_isValid = false;
    bool m_ownsRequest = false;   // The client request (and its lock) is owned by this stream
    uint8_t m_b64Cache[4];         // Stores leftover decoded binary bytes
    size_t m_b64CacheLen = 0;      // How many bytes are currently in the cache
    size_t m_b64CachePos = 0;      // Current read position in the cache
};

#endif // __HTTPS_CLIENT_H
