#ifndef __EM_NET_H__
#define __EM_NET_H__

#include <atomic>
#include <esp_netif.h>
#include <sys/socket.h>
#include <netdb.h>

#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "esp_http_client.h"

// The internet connection check type
enum class EmNetInternetCheckType: uint8_t {
    none = 0, // No check: internet connection is always assumed as available.
    udp  = 1, // A DNS query sent to public DNS servers (~160 bytes, no handshake, no name resolution).
              // However, some networks might block external DNS servers, in case use the TCP version.
    tcp  = 2  // An HTTP HEAD request (~1-2 KB: name resolution, TCP handshake, HTTP request/response).
              // Use this TCP alternative in case UDP port is blocked by any firewall or network configuration.
};

// Public DNS servers used by the UDP internet check (tried in this order)
constexpr const char* const emNetDnsProbeServers[] = { "8.8.8.8", "1.1.1.1" };


// This class is a networking helper. 
// Using EmNet::init() ensures the 'esp_netif_init' is called ONLY ONCE.
class EmNet {
public:
    // Initialize the Idf underlying TCP/IP stack
    static bool init() {
        // Thread safe "call once": concurrent callers wait until 'esp_netif_init' is done
        static const bool initialized = []() {
            ESP_ERROR_CHECK(esp_netif_init()); // Pass or abort!
            return true;
        }();
        m_initialized = initialized;
        return initialized;
    }

    // Checks the internet connection with the given method.
    // The check is retried up to 'attempts' times ('retryDelayMs' apart) before reporting
    // no internet, so a single lost packet (e.g. right after getting the IP) is not a failure.
    // NOTE: 'EmNetInternetCheckType::none' always returns true (i.e. check disabled).
    // NOTE: this call blocks. Worst case with UDP (no internet) and default values:
    //       3 attempts * 2 servers * 1s + 2 * 0.5s = ~7 seconds.
    static bool checkInternetConnection(EmNetInternetCheckType checkType,
                                        uint8_t attempts = 3,
                                        uint32_t retryDelayMs = 500) {
        if (checkType == EmNetInternetCheckType::none) {
            return true; // No check requested: assume internet is available
        }
        if (attempts == 0) {
            attempts = 1;
        }
        for (uint8_t i = 0; i < attempts; i++) {
            if (i > 0) {
                vTaskDelay(pdMS_TO_TICKS(retryDelayMs));
            }
            bool hasInternet = false;
            switch (checkType) {
            case EmNetInternetCheckType::udp:
                hasInternet = checkInternetConnectionUDP();
                break;
            case EmNetInternetCheckType::tcp:
                hasInternet = checkInternetConnectionTCP();
                break;
            default:
                return true; // Unknown check type: do not block the connection
            }
            if (hasInternet) {
                return true;
            }
        }
        return false;
    }

    // Checks the internet connection via UDP by sending a DNS query to public DNS servers
    // (see 'emNetDnsProbeServers') and waiting for the matching response.
    // Each server is tried in order until one answers.
    // NOTE: networks blocking external DNS servers make this check fail: use the TCP version.
    // NOTE: captive portals answering DNS queries themselves make this check succeed.
    static bool checkInternetConnectionUDP(int timeoutMs = 1000) {
        for (const char* server : emNetDnsProbeServers) {
            if (dnsProbe_(server, timeoutMs)) {
                return true;
            }
        }
        return false;
    }

    // Checks the internet connection via TCP.
    // This method is slower than UDP and consumes more data since it requires a handshake.
    // Use this TCP alternative in case UDP port is blocked by any firewall or network configuration.  
    // The default timeout is 3 seconds, but you can specify a different value in milliseconds.
    static bool checkInternetConnectionTCP(int timeoutMs = 3000) {
        // Configure the HTTP client
        esp_http_client_config_t config = {};         
        config.url = "http://google.com"; 
        config.method = HTTP_METHOD_HEAD;          // HEAD method downloads headers only
        config.timeout_ms = timeoutMs?timeoutMs:1; // Prevent locking the thread (since 0 means 5 seconds we set 1 millisecond)
        config.disable_auto_redirect = false;      // Automatically follow standard redirects
        config.skip_cert_common_name_check = true; // Skip certificate common name check for HTTPS

        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (client == NULL) {
            return false;
        }

        bool hasInternet = false;
        // Execute the request synchronously (blocks for up to timeout_ms)
        esp_err_t err = esp_http_client_perform(client);
        if (err == ESP_OK) {
            int status_code = esp_http_client_get_status_code(client);
            // A 2xx or 3xx status code guarantees internet routing is working
            if (status_code >= 200 && status_code < 400) {
                hasInternet = true;
            }
        }
        esp_http_client_cleanup(client);
        return hasInternet;
    }

private:
    // No need to create an object
    EmNet() {};

    // Sends a minimal DNS query ("google.com", type A) to 'dnsServer' and waits up to 'timeoutMs'
    // for the response. True if a response with the same transaction id comes from that server.
    static bool dnsProbe_(const char* dnsServer, int timeoutMs) {
        int sock = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock < 0) {
            return false;
        }
        struct timeval tv;
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        lwip_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        struct sockaddr_in dst;
        memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port = PP_HTONS(53);
        dst.sin_addr.s_addr = ipaddr_addr(dnsServer);

        // DNS header (id, flags: recursion desired, 1 question) + question "google.com" A IN
        const uint16_t id = static_cast<uint16_t>(esp_random());
        const uint8_t query[] = {
            static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id & 0xFF),
            0x01, 0x00,  // flags: standard query, recursion desired
            0x00, 0x01,  // questions: 1
            0x00, 0x00,  // answers: 0
            0x00, 0x00,  // authority records: 0
            0x00, 0x00,  // additional records: 0
            6, 'g', 'o', 'o', 'g', 'l', 'e', 3, 'c', 'o', 'm', 0,
            0x00, 0x01,  // type: A
            0x00, 0x01   // class: IN
        };

        bool ok = false;
        if (lwip_sendto(sock, query, sizeof(query), 0,
                        (struct sockaddr*)&dst, sizeof(dst)) == static_cast<int>(sizeof(query))) {
            uint8_t res[64]; // Only the header is checked: a longer response is just truncated
            struct sockaddr_in from;
            memset(&from, 0, sizeof(from));
            socklen_t fromLen = sizeof(from);
            int len = lwip_recvfrom(sock, res, sizeof(res), 0, (struct sockaddr*)&from, &fromLen);
            ok = len >= 12 &&
                 res[0] == query[0] && res[1] == query[1] &&    // same transaction id
                 (res[2] & 0x80) != 0 &&                        // it is a response
                 from.sin_addr.s_addr == dst.sin_addr.s_addr;   // from the server we asked
        }
        lwip_close(sock);
        return ok;
    }

    inline static std::atomic<bool> m_initialized = false;
};

#endif //__EM_NET_H__