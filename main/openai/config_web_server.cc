#include "config_web_server.h"

#include <cJSON.h>
#include <esp_log.h>

#include <algorithm>
#include <string>

#include "application.h"
#include "cjson_utils.h"
#include "ntfy_client.h"
#include "ntfy_config.h"
#include "openai_client.h"
#include "openai_config.h"
#include "system_info.h"

namespace {
constexpr const char* TAG = "ConfigWeb";
constexpr size_t kMaxBodyBytes = 4096;

bool ReadBody(httpd_req_t* req, std::string& out) {
    if (req->content_len <= 0 || static_cast<size_t>(req->content_len) > kMaxBodyBytes) {
        return false;
    }
    out.resize(req->content_len);
    size_t received = 0;
    while (received < out.size()) {
        int r = httpd_req_recv(req, out.data() + received, out.size() - received);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            return false;
        }
        received += static_cast<size_t>(r);
    }
    return true;
}

void SendJson(httpd_req_t* req, const char* status, const std::string& json) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json.c_str(), json.size());
}

const char* kIndexHtml = R"HTML(<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>OpenAI Voice Assistant Config</title>
<style>
body{font-family:system-ui,sans-serif;max-width:680px;margin:24px auto;padding:0 16px;background:#f7f8fa;color:#222}
h1{font-size:1.4rem;margin-bottom:4px}
.card{background:#fff;border-radius:10px;padding:16px;margin:14px 0;box-shadow:0 1px 4px rgba(0,0,0,.08)}
label{display:block;font-size:.85rem;font-weight:600;margin-top:10px}
input,select,textarea{width:100%;box-sizing:border-box;padding:8px;margin-top:4px;border:1px solid #ccc;border-radius:6px;font-size:.95rem}
button{margin-top:12px;padding:9px 16px;border:none;border-radius:6px;background:#1976d2;color:#fff;font-weight:600;cursor:pointer}
button.sec{background:#555;margin-left:8px}
#msg{margin-top:10px;font-size:.9rem;color:#1565c0}
</style>
</head>
<body>
<h1>OpenAI Voice Assistant</h1>
<div class="card">
<label>Base URL</label><input id="base_url" placeholder="https://api.openai.com/v1">
<label>API Key (leave blank to keep existing)</label><input id="api_key" type="password" placeholder="sk-...">
<label>LLM Model</label><input id="llm_model">
<label>STT Model</label><input id="stt_model">
<label>TTS Model</label><input id="tts_model">
<label>TTS Voice</label><input id="tts_voice">
<label>TTS Format</label>
<select id="tts_format"><option value="pcm">pcm (24kHz raw)</option><option value="opus">opus (ogg)</option><option value="mp3">mp3</option></select>
<label>System Prompt</label><textarea id="system_prompt" rows="3"></textarea>
<label>Max History Turns</label><input id="max_history_turns" type="number" min="0" max="20">
<label>VAD Silence (ms)</label><input id="vad_silence_ms" type="number" min="300" max="5000">
<label>Max Record (ms)</label><input id="max_record_ms" type="number" min="2000" max="30000">
<button onclick="saveCfg()">Save Config</button>
<button class="sec" onclick="clearHist()">Clear History</button>
<div id="msg"></div>
</div>
<div class="card">
<h2>ntfy Subscription (WebSocket)</h2>
<label><input id="ntfy_enabled" type="checkbox" style="width:auto"> Enable ntfy Subscription</label>
<label>Server URL</label><input id="ntfy_server_url" placeholder="https://ntfy.sh">
<label>Topic</label><input id="ntfy_topic" placeholder="my-home-alerts">
<label>Auth Token (leave blank to keep existing)</label><input id="ntfy_auth_token" type="password" placeholder="tk_...">
<label>Min Priority (1-5)</label><input id="ntfy_min_priority" type="number" min="1" max="5">
<button onclick="saveNtfy()">Save ntfy</button>
<div id="ntfy_msg" style="margin-top:8px;font-size:.9rem;color:#1565c0"></div>
</div>
<div class="card">
<label>Test Prompt / TTS</label>
<input id="test_text" placeholder="Hello, what time is it?">
<button onclick="sendChat()">Send to LLM + TTS</button>
<button class="sec" onclick="sendSpeak()">Speak Only (TTS)</button>
</div>
<script>
async function loadCfg(){
  const r=await fetch('/api/config');const d=await r.json();
  for(const k of ['base_url','llm_model','stt_model','tts_model','tts_voice','tts_format','system_prompt','max_history_turns','vad_silence_ms','max_record_ms']){
    if(d[k]!==undefined) document.getElementById(k).value=d[k];
  }
  document.getElementById('api_key').placeholder=d.api_key_set?'(configured - leave blank to keep)':'sk-...';
}
async function loadNtfy(){
  const r=await fetch('/api/ntfy');const d=await r.json();
  document.getElementById('ntfy_enabled').checked=!!d.enabled;
  document.getElementById('ntfy_server_url').value=d.server_url||'';
  document.getElementById('ntfy_topic').value=d.topic||'';
  document.getElementById('ntfy_min_priority').value=d.min_priority||1;
  document.getElementById('ntfy_auth_token').placeholder=d.auth_token_set?'(configured - leave blank to keep)':'tk_...';
  document.getElementById('ntfy_msg').textContent=d.connected?'WebSocket connected':'Not connected';
}
async function saveCfg(){
  const body={};
  for(const k of ['base_url','llm_model','stt_model','tts_model','tts_voice','tts_format','system_prompt']){
    body[k]=document.getElementById(k).value;
  }
  const ak=document.getElementById('api_key').value;
  if(ak) body.api_key=ak;
  body.max_history_turns=parseInt(document.getElementById('max_history_turns').value,10)||6;
  body.vad_silence_ms=parseInt(document.getElementById('vad_silence_ms').value,10)||1200;
  body.max_record_ms=parseInt(document.getElementById('max_record_ms').value,10)||12000;
  const r=await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});
  document.getElementById('msg').textContent=r.ok?'Saved!':'Save failed';
  document.getElementById('api_key').value='';
  loadCfg();
}
async function saveNtfy(){
  const body={
    enabled:document.getElementById('ntfy_enabled').checked,
    server_url:document.getElementById('ntfy_server_url').value,
    topic:document.getElementById('ntfy_topic').value,
    min_priority:parseInt(document.getElementById('ntfy_min_priority').value,10)||1
  };
  const tk=document.getElementById('ntfy_auth_token').value;
  if(tk) body.auth_token=tk;
  const r=await fetch('/api/ntfy',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});
  document.getElementById('ntfy_msg').textContent=r.ok?'Saved!':'Save failed';
  document.getElementById('ntfy_auth_token').value='';
  setTimeout(loadNtfy,1000);
}
async function clearHist(){await fetch('/api/clear_history',{method:'POST'});document.getElementById('msg').textContent='History cleared';}
async function sendChat(){const t=document.getElementById('test_text').value;if(!t)return;await fetch('/api/chat',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({text:t})});}
async function sendSpeak(){const t=document.getElementById('test_text').value;if(!t)return;await fetch('/api/speak',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({text:t})});}
loadCfg();loadNtfy();
</script>
</body>
</html>)HTML";
}  // namespace

ConfigWebServer::~ConfigWebServer() { Stop(); }

bool ConfigWebServer::Start(OpenAiClient* client, NtfyClient* ntfy_client, int port) {
    if (server_ != nullptr) {
        return true;
    }
    client_ = client;
    ntfy_client_ = ntfy_client;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = static_cast<uint16_t>(port);
    config.ctrl_port = static_cast<uint16_t>(port + 100);
    config.max_uri_handlers = 12;
    config.stack_size = 6144;

    if (httpd_start(&server_, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start config web server on port %d", port);
        server_ = nullptr;
        return false;
    }

    const httpd_uri_t uris[] = {
        {"/", HTTP_GET, HandleRootGet, this},
        {"/api/config", HTTP_GET, HandleConfigGet, this},
        {"/api/config", HTTP_POST, HandleConfigPost, this},
        {"/api/ntfy", HTTP_GET, HandleNtfyGet, this},
        {"/api/ntfy", HTTP_POST, HandleNtfyPost, this},
        {"/api/chat", HTTP_POST, HandleChatPost, this},
        {"/api/speak", HTTP_POST, HandleSpeakPost, this},
        {"/api/clear_history", HTTP_POST, HandleClearHistoryPost, this},
        {"/api/status", HTTP_GET, HandleStatusGet, this},
    };
    for (const auto& uri : uris) {
        httpd_register_uri_handler(server_, &uri);
    }

    ESP_LOGI(TAG, "OpenAI + ntfy config web server listening on port %d", port);
    return true;
}

void ConfigWebServer::Stop() {
    if (server_ != nullptr) {
        httpd_stop(server_);
        server_ = nullptr;
    }
}

esp_err_t ConfigWebServer::HandleRootGet(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, kIndexHtml, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

esp_err_t ConfigWebServer::HandleConfigGet(httpd_req_t* req) {
    auto* self = static_cast<ConfigWebServer*>(req->user_ctx);
    OpenAiConfig cfg = self->client_ ? self->client_->GetConfig() : OpenAiConfig::Load();

    CJsonUniquePtr root(cJSON_CreateObject());
    cJSON_AddStringToObject(root.get(), "base_url", cfg.base_url.c_str());
    cJSON_AddBoolToObject(root.get(), "api_key_set", !cfg.api_key.empty());
    cJSON_AddStringToObject(root.get(), "llm_model", cfg.llm_model.c_str());
    cJSON_AddStringToObject(root.get(), "stt_model", cfg.stt_model.c_str());
    cJSON_AddStringToObject(root.get(), "tts_model", cfg.tts_model.c_str());
    cJSON_AddStringToObject(root.get(), "tts_voice", cfg.tts_voice.c_str());
    cJSON_AddStringToObject(root.get(), "tts_format", cfg.tts_format.c_str());
    cJSON_AddStringToObject(root.get(), "system_prompt", cfg.system_prompt.c_str());
    cJSON_AddNumberToObject(root.get(), "max_history_turns", cfg.max_history_turns);
    cJSON_AddNumberToObject(root.get(), "vad_silence_ms", cfg.vad_silence_ms);
    cJSON_AddNumberToObject(root.get(), "max_record_ms", cfg.max_record_ms);
    cJSON_AddNumberToObject(root.get(), "http_timeout_ms", cfg.http_timeout_ms);

    CJsonStringUniquePtr printed(cJSON_PrintUnformatted(root.get()));
    SendJson(req, "200 OK", printed ? printed.get() : "{}");
    return ESP_OK;
}

esp_err_t ConfigWebServer::HandleConfigPost(httpd_req_t* req) {
    auto* self = static_cast<ConfigWebServer*>(req->user_ctx);
    std::string body;
    if (!ReadBody(req, body)) {
        SendJson(req, "400 Bad Request", "{\"error\":\"invalid body\"}");
        return ESP_OK;
    }

    CJsonUniquePtr root(cJSON_Parse(body.c_str()));
    if (!root) {
        SendJson(req, "400 Bad Request", "{\"error\":\"invalid json\"}");
        return ESP_OK;
    }

    OpenAiConfig cfg = self->client_ ? self->client_->GetConfig() : OpenAiConfig::Load();
    auto read_str = [&root](const char* key, std::string& target) {
        cJSON* item = cJSON_GetObjectItem(root.get(), key);
        if (cJSON_IsString(item)) {
            target = item->valuestring;
        }
    };
    auto read_int = [&root](const char* key, int32_t& target) {
        cJSON* item = cJSON_GetObjectItem(root.get(), key);
        if (cJSON_IsNumber(item)) {
            target = item->valueint;
        }
    };

    read_str("base_url", cfg.base_url);
    cJSON* key_item = cJSON_GetObjectItem(root.get(), "api_key");
    if (cJSON_IsString(key_item) && key_item->valuestring[0] != '\0') {
        cfg.api_key = key_item->valuestring;
    }
    read_str("llm_model", cfg.llm_model);
    read_str("stt_model", cfg.stt_model);
    read_str("tts_model", cfg.tts_model);
    read_str("tts_voice", cfg.tts_voice);
    read_str("tts_format", cfg.tts_format);
    read_str("system_prompt", cfg.system_prompt);
    read_int("max_history_turns", cfg.max_history_turns);
    read_int("vad_silence_ms", cfg.vad_silence_ms);
    read_int("max_record_ms", cfg.max_record_ms);
    read_int("http_timeout_ms", cfg.http_timeout_ms);

    if (self->client_) {
        self->client_->UpdateConfig(cfg);
    } else {
        OpenAiConfig::Save(cfg);
    }

    SendJson(req, "200 OK", "{\"ok\":true}");
    return ESP_OK;
}

esp_err_t ConfigWebServer::HandleChatPost(httpd_req_t* req) {
    std::string body;
    if (!ReadBody(req, body)) {
        SendJson(req, "400 Bad Request", "{\"error\":\"invalid body\"}");
        return ESP_OK;
    }
    CJsonUniquePtr root(cJSON_Parse(body.c_str()));
    cJSON* text = root ? cJSON_GetObjectItem(root.get(), "text") : nullptr;
    if (!cJSON_IsString(text) || text->valuestring[0] == '\0') {
        SendJson(req, "400 Bad Request", "{\"error\":\"missing text\"}");
        return ESP_OK;
    }
    Application::GetInstance().SendTextPrompt(text->valuestring);
    SendJson(req, "200 OK", "{\"ok\":true}");
    return ESP_OK;
}

esp_err_t ConfigWebServer::HandleSpeakPost(httpd_req_t* req) {
    std::string body;
    if (!ReadBody(req, body)) {
        SendJson(req, "400 Bad Request", "{\"error\":\"invalid body\"}");
        return ESP_OK;
    }
    CJsonUniquePtr root(cJSON_Parse(body.c_str()));
    cJSON* text = root ? cJSON_GetObjectItem(root.get(), "text") : nullptr;
    if (!cJSON_IsString(text) || text->valuestring[0] == '\0') {
        SendJson(req, "400 Bad Request", "{\"error\":\"missing text\"}");
        return ESP_OK;
    }
    cJSON* title = cJSON_GetObjectItem(root.get(), "title");
    std::string title_str = cJSON_IsString(title) ? title->valuestring : "";
    Application::GetInstance().SpeakText(title_str, text->valuestring);
    SendJson(req, "200 OK", "{\"ok\":true}");
    return ESP_OK;
}

esp_err_t ConfigWebServer::HandleClearHistoryPost(httpd_req_t* req) {
    auto* self = static_cast<ConfigWebServer*>(req->user_ctx);
    if (self->client_) {
        self->client_->ClearHistory();
    }
    SendJson(req, "200 OK", "{\"ok\":true}");
    return ESP_OK;
}

esp_err_t ConfigWebServer::HandleNtfyGet(httpd_req_t* req) {
    auto* self = static_cast<ConfigWebServer*>(req->user_ctx);
    NtfyConfig cfg = self->ntfy_client_ ? self->ntfy_client_->GetConfig() : NtfyConfig::Load();

    CJsonUniquePtr root(cJSON_CreateObject());
    cJSON_AddBoolToObject(root.get(), "enabled", cfg.enabled);
    cJSON_AddStringToObject(root.get(), "server_url", cfg.server_url.c_str());
    cJSON_AddStringToObject(root.get(), "topic", cfg.topic.c_str());
    cJSON_AddBoolToObject(root.get(), "auth_token_set", !cfg.auth_token.empty());
    cJSON_AddNumberToObject(root.get(), "min_priority", cfg.min_priority);
    cJSON_AddBoolToObject(root.get(), "connected",
                          self->ntfy_client_ && self->ntfy_client_->IsConnected());

    CJsonStringUniquePtr printed(cJSON_PrintUnformatted(root.get()));
    SendJson(req, "200 OK", printed ? printed.get() : "{}");
    return ESP_OK;
}

esp_err_t ConfigWebServer::HandleNtfyPost(httpd_req_t* req) {
    auto* self = static_cast<ConfigWebServer*>(req->user_ctx);
    std::string body;
    if (!ReadBody(req, body)) {
        SendJson(req, "400 Bad Request", "{\"error\":\"invalid body\"}");
        return ESP_OK;
    }

    CJsonUniquePtr root(cJSON_Parse(body.c_str()));
    if (!root) {
        SendJson(req, "400 Bad Request", "{\"error\":\"invalid json\"}");
        return ESP_OK;
    }

    NtfyConfig cfg = self->ntfy_client_ ? self->ntfy_client_->GetConfig() : NtfyConfig::Load();
    cJSON* enabled = cJSON_GetObjectItem(root.get(), "enabled");
    if (cJSON_IsBool(enabled)) {
        cfg.enabled = cJSON_IsTrue(enabled);
    }
    cJSON* server = cJSON_GetObjectItem(root.get(), "server_url");
    if (cJSON_IsString(server)) {
        cfg.server_url = server->valuestring;
    }
    cJSON* topic = cJSON_GetObjectItem(root.get(), "topic");
    if (cJSON_IsString(topic)) {
        cfg.topic = topic->valuestring;
    }
    cJSON* token = cJSON_GetObjectItem(root.get(), "auth_token");
    if (cJSON_IsString(token) && token->valuestring[0] != '\0') {
        cfg.auth_token = token->valuestring;
    }
    cJSON* prio = cJSON_GetObjectItem(root.get(), "min_priority");
    if (cJSON_IsNumber(prio)) {
        cfg.min_priority = prio->valueint;
    }

    if (self->ntfy_client_) {
        self->ntfy_client_->UpdateConfig(cfg);
    } else {
        NtfyConfig::Save(cfg);
    }

    SendJson(req, "200 OK", "{\"ok\":true}");
    return ESP_OK;
}

esp_err_t ConfigWebServer::HandleStatusGet(httpd_req_t* req) {
    auto* self = static_cast<ConfigWebServer*>(req->user_ctx);
    auto& app = Application::GetInstance();
    CJsonUniquePtr root(cJSON_CreateObject());
    cJSON_AddStringToObject(root.get(), "state",
                            DeviceStateMachine::GetStateName(app.GetDeviceState()));
    cJSON_AddNumberToObject(root.get(), "free_heap",
                            static_cast<double>(SystemInfo::GetFreeHeapSize()));
    cJSON_AddStringToObject(root.get(), "version", SystemInfo::GetUserAgent().c_str());
    cJSON_AddBoolToObject(root.get(), "ntfy_connected",
                          self->ntfy_client_ && self->ntfy_client_->IsConnected());

    CJsonStringUniquePtr printed(cJSON_PrintUnformatted(root.get()));
    SendJson(req, "200 OK", printed ? printed.get() : "{}");
    return ESP_OK;
}
