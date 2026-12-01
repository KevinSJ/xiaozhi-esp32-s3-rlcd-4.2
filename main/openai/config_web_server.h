#ifndef CONFIG_WEB_SERVER_H
#define CONFIG_WEB_SERVER_H

#include <esp_http_server.h>

class OpenAiClient;
class NtfyClient;

class ConfigWebServer {
public:
    ConfigWebServer() = default;
    ~ConfigWebServer();

    bool Start(OpenAiClient* client, NtfyClient* ntfy_client, int port);
    void Stop();
    bool IsRunning() const { return server_ != nullptr; }

private:
    httpd_handle_t server_ = nullptr;
    OpenAiClient* client_ = nullptr;
    NtfyClient* ntfy_client_ = nullptr;

    static esp_err_t HandleRootGet(httpd_req_t* req);
    static esp_err_t HandleConfigGet(httpd_req_t* req);
    static esp_err_t HandleConfigPost(httpd_req_t* req);
    static esp_err_t HandleNtfyGet(httpd_req_t* req);
    static esp_err_t HandleNtfyPost(httpd_req_t* req);
    static esp_err_t HandleChatPost(httpd_req_t* req);
    static esp_err_t HandleSpeakPost(httpd_req_t* req);
    static esp_err_t HandleClearHistoryPost(httpd_req_t* req);
    static esp_err_t HandleStatusGet(httpd_req_t* req);
};

#endif  // CONFIG_WEB_SERVER_H
