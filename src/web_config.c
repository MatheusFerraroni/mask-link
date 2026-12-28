#include "web_config.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_config.h"
#include "connectivity.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "event_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "status_led.h"
#include "storage.h"
#include "wifi_manager.h"

static const char *TAG = "web_config";
static httpd_handle_t s_server;
static struct in_addr s_ap_address;

static void html_escape(char *dst, size_t dst_size, const char *src)
{
    size_t out = 0;

    if (dst_size == 0) {
        return;
    }

    while (src != NULL && *src != '\0' && out + 1 < dst_size) {
        const char *replacement = NULL;

        switch (*src) {
        case '&':
            replacement = "&amp;";
            break;
        case '<':
            replacement = "&lt;";
            break;
        case '>':
            replacement = "&gt;";
            break;
        case '"':
            replacement = "&quot;";
            break;
        case '\'':
            replacement = "&#39;";
            break;
        default:
            break;
        }

        if (replacement != NULL) {
            size_t replacement_len = strlen(replacement);
            if (out + replacement_len >= dst_size) {
                break;
            }
            memcpy(dst + out, replacement, replacement_len);
            out += replacement_len;
        } else {
            dst[out++] = *src;
        }

        src++;
    }

    dst[out] = '\0';
}

static void json_escape(char *dst, size_t dst_size, const char *src)
{
    size_t out = 0;

    if (dst_size == 0) {
        return;
    }

    while (src != NULL && *src != '\0' && out + 1 < dst_size) {
        if ((*src == '"' || *src == '\\') && out + 2 < dst_size) {
            dst[out++] = '\\';
            dst[out++] = *src++;
        } else if ((unsigned char)*src >= 0x20) {
            dst[out++] = *src++;
        } else {
            src++;
        }
    }

    dst[out] = '\0';
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static void url_decode(char *dst, size_t dst_size, const char *src)
{
    size_t out = 0;

    if (dst_size == 0) {
        return;
    }

    while (src != NULL && *src != '\0' && out + 1 < dst_size) {
        if (*src == '+') {
            dst[out++] = ' ';
            src++;
        } else if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
            int high = hex_value(src[1]);
            int low = hex_value(src[2]);
            dst[out++] = (char)((high << 4) | low);
            src += 3;
        } else {
            dst[out++] = *src++;
        }
    }

    dst[out] = '\0';
}

static esp_err_t read_request_body(httpd_req_t *req, size_t max_len, char **body_out)
{
    if (req->content_len <= 0 || req->content_len > max_len) {
        ESP_LOGE(TAG, "POST inválido: tamanho %d", req->content_len);
        return ESP_ERR_INVALID_ARG;
    }

    char *body = calloc(1, req->content_len + 1);
    if (body == NULL) {
        ESP_LOGE(TAG, "Sem memória para receber POST");
        return ESP_ERR_NO_MEM;
    }

    int received = 0;
    while (received < req->content_len) {
        int ret = httpd_req_recv(req, body + received, req->content_len - received);
        if (ret <= 0) {
            free(body);
            ESP_LOGE(TAG, "Falha ao receber POST: %d", ret);
            return ESP_FAIL;
        }
        received += ret;
    }

    *body_out = body;
    return ESP_OK;
}

static bool parse_form_value(char *body, const char *target_key, char *value, size_t value_size)
{
    char *saveptr = NULL;

    if (value_size == 0) {
        return false;
    }
    value[0] = '\0';

    for (char *pair = strtok_r(body, "&", &saveptr); pair != NULL; pair = strtok_r(NULL, "&", &saveptr)) {
        char *equals = strchr(pair, '=');
        if (equals == NULL) {
            continue;
        }

        *equals = '\0';
        char key[24];
        url_decode(key, sizeof(key), pair);
        if (strcmp(key, target_key) == 0) {
            url_decode(value, value_size, equals + 1);
            return value[0] != '\0';
        }
    }

    return false;
}

static bool parse_sta_form(char *body, char *ssid, size_t ssid_size, char *password, size_t password_size,
                           bool *open_network)
{
    char *saveptr = NULL;

    ssid[0] = '\0';
    password[0] = '\0';
    *open_network = false;

    for (char *pair = strtok_r(body, "&", &saveptr); pair != NULL; pair = strtok_r(NULL, "&", &saveptr)) {
        char *equals = strchr(pair, '=');
        if (equals == NULL) {
            continue;
        }

        *equals = '\0';
        char key[24];
        char value[STORAGE_WIFI_PASSWORD_MAX_LEN];
        url_decode(key, sizeof(key), pair);
        url_decode(value, sizeof(value), equals + 1);

        if (strcmp(key, "ssid") == 0) {
            strlcpy(ssid, value, ssid_size);
        } else if (strcmp(key, "password") == 0) {
            strlcpy(password, value, password_size);
        } else if (strcmp(key, "open_network") == 0) {
            *open_network = strcmp(value, "1") == 0;
        }
    }

    return ssid[0] != '\0';
}

static bool parse_ap_form(char *body, app_config_t *config)
{
    char *saveptr = NULL;
    char max_clients[8] = { 0 };

    app_config_defaults(config);

    for (char *pair = strtok_r(body, "&", &saveptr); pair != NULL; pair = strtok_r(NULL, "&", &saveptr)) {
        char *equals = strchr(pair, '=');
        if (equals == NULL) {
            continue;
        }

        *equals = '\0';
        char key[24];
        char value[APP_CONFIG_AP_SSID_MAX_LEN];
        url_decode(key, sizeof(key), pair);
        url_decode(value, sizeof(value), equals + 1);

        if (strcmp(key, "ap_ssid") == 0) {
            strlcpy(config->ap_ssid, value, sizeof(config->ap_ssid));
        } else if (strcmp(key, "ap_max_clients") == 0) {
            strlcpy(max_clients, value, sizeof(max_clients));
        } else if (strcmp(key, "ap_ip") == 0) {
            strlcpy(config->ap_ip, value, sizeof(config->ap_ip));
        } else if (strcmp(key, "dhcp_start") == 0) {
            strlcpy(config->dhcp_start, value, sizeof(config->dhcp_start));
        } else if (strcmp(key, "dhcp_end") == 0) {
            strlcpy(config->dhcp_end, value, sizeof(config->dhcp_end));
        }
    }

    config->ap_max_clients = (uint8_t)atoi(max_clients);
    return app_config_validate_ap(config) == ESP_OK;
}

static void delayed_reboot_task(void *arg)
{
    uint32_t delay_ms = (uint32_t)(uintptr_t)arg;
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    ESP_LOGI(TAG, "Reiniciando ESP32 por requisição web");
    esp_restart();
}

static void schedule_reboot(uint32_t delay_ms)
{
    xTaskCreate(delayed_reboot_task, "web_reboot", 2048, (void *)(uintptr_t)delay_ms, 5, NULL);
}

static esp_err_t redirect_home(httpd_req_t *req, const char *message)
{
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_sendstr(req, message);
}

static esp_err_t index_get_handler(httpd_req_t *req)
{
    char ssid_html[STORAGE_WIFI_SSID_MAX_LEN * 6];
    char ap_ssid_html[APP_CONFIG_AP_SSID_MAX_LEN * 6];
    char ap_password_html[sizeof(APP_CONFIG_AP_PASSWORD) * 6];
    char ap_ip_html[APP_CONFIG_IPV4_STR_MAX_LEN * 6];
    char dhcp_start_html[APP_CONFIG_IPV4_STR_MAX_LEN * 6];
    char dhcp_end_html[APP_CONFIG_IPV4_STR_MAX_LEN * 6];
    char dns_html[STORAGE_DNS_SERVER_MAX_LEN * 6];
    wifi_manager_status_t status;

    wifi_manager_get_status(&status);
    html_escape(ssid_html, sizeof(ssid_html), status.ssid);
    html_escape(ap_ssid_html, sizeof(ap_ssid_html), status.ap_config.ap_ssid);
    html_escape(ap_password_html, sizeof(ap_password_html), APP_CONFIG_AP_PASSWORD);
    html_escape(ap_ip_html, sizeof(ap_ip_html), status.ap_config.ap_ip);
    html_escape(dhcp_start_html, sizeof(dhcp_start_html), status.ap_config.dhcp_start);
    html_escape(dhcp_end_html, sizeof(dhcp_end_html), status.ap_config.dhcp_end);
    html_escape(dns_html, sizeof(dns_html), status.dns_server);

    const size_t page_size = 24000;
    char *page = calloc(1, page_size);
    if (page == NULL) {
        ESP_LOGE(TAG, "Sem memoria para montar pagina");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Sem memoria");
        return ESP_FAIL;
    }

    int written = snprintf(
        page,
        page_size,
        "<!doctype html><html lang=\"pt-BR\"><head>"
        "<meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>MaskLink ESP32</title>"
        "<style>"
        ":root{color-scheme:light;--b:#d8dee4;--p:#1463ff;--d:#b42318;--bg:#f5f7fa;--fg:#17202a}"
        "body{font-family:Arial,sans-serif;margin:0;background:var(--bg);color:var(--fg)}"
        "main{max-width:980px;margin:0 auto;padding:20px}"
        "h1{font-size:24px;margin:6px 0 18px}h2{font-size:18px;margin:0 0 12px}"
        "section{background:white;border:1px solid var(--b);border-radius:8px;padding:16px;margin:0 0 14px}"
        ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(220px,1fr));gap:10px}.kv{padding:8px;border-bottom:1px solid #edf1f5}"
        ".kv b{display:block;font-size:12px;color:#536471}.kv span{font-size:15px}"
        "label{display:block;margin-top:10px;font-weight:700;font-size:14px}"
        "input{width:100%%;box-sizing:border-box;margin-top:5px;padding:10px;border:1px solid #b8c2cc;border-radius:4px;font-size:15px}"
        "input[type=checkbox]{width:auto}"
        "button{margin-top:12px;padding:10px 12px;border:0;border-radius:4px;background:var(--p);color:white;font-size:15px;font-weight:700;cursor:pointer}"
        "button.secondary{background:#475569}button.danger{background:var(--d)}button.inline{width:auto;margin-right:8px}"
        "table{width:100%%;border-collapse:collapse}th,td{text-align:left;border-bottom:1px solid #edf1f5;padding:8px;font-size:14px}"
        ".actions form{display:inline}.muted{color:#536471;font-size:13px}.ok{color:#067647}.bad{color:#b42318}"
        "#scan-results button{background:#eef4ff;color:#123a7a;border:1px solid #b8cdf8;margin:4px 4px 0 0}"
        ".qrbox{display:flex;flex-wrap:wrap;gap:16px;align-items:center}.qrbox canvas{width:220px;height:220px;image-rendering:pixelated;border:1px solid var(--b);background:white;padding:8px}"
        ".rssi-ref{font-size:12px;color:#536471;margin-top:4px;line-height:1.35}"
        "pre{white-space:pre-wrap;background:#101828;color:#f2f4f7;border-radius:6px;padding:10px;max-height:260px;overflow:auto}"
        "</style>"
        "<script>"
        "function t(v){return v===undefined||v===null||v===''?'-':v}"
        "let lastQrSsid='';"
        "function escWifi(v){return String(v||'').replace(/[\\\\;,:]/g,function(c){return '\\\\'+c})}"
        "function wifiQrPayload(ssid){const password=document.getElementById('ap-qr-password').textContent;return 'WIFI:T:WPA;S:'+escWifi(ssid)+';P:'+escWifi(password)+';;'}"
        "function utf8(s){if(window.TextEncoder)return Array.from(new TextEncoder().encode(s));let a=[];for(let i=0;i<s.length;i++){let c=s.charCodeAt(i);if(c<128)a.push(c);else if(c<2048)a.push(192|c>>6,128|c&63);else a.push(224|c>>12,128|c>>6&63,128|c&63)}return a}"
        "function gfMul(x,y){let z=0;for(let i=7;i>=0;i--){z=(z<<1)^((z>>>7)*285);if((y>>>i)&1)z^=x}return z&255}"
        "function rsDiv(d){let r=Array(d).fill(0);r[d-1]=1;let root=1;for(let i=0;i<d;i++){for(let j=0;j<d;j++){r[j]=gfMul(r[j],root);if(j+1<d)r[j]^=r[j+1]}root=gfMul(root,2)}return r}"
        "function rsRem(data,div){let r=Array(div.length).fill(0);data.forEach(function(b){let f=b^r.shift();r.push(0);for(let i=0;i<div.length;i++)r[i]^=gfMul(div[i],f)});return r}"
        "function qrBits(data){let bits=[];function put(v,n){for(let i=n-1;i>=0;i--)bits.push((v>>>i)&1)}put(4,4);put(data.length,8);data.forEach(b=>put(b,8));put(0,Math.min(4,108*8-bits.length));while(bits.length%%8)bits.push(0);let cw=[];for(let i=0;i<bits.length;i+=8)cw.push(bits.slice(i,i+8).reduce((a,b)=>a*2+b,0));for(let p=0xec;cw.length<108;p^=0xfd)cw.push(p);let out=[];cw.concat(rsRem(cw,rsDiv(26))).forEach(b=>{for(let i=7;i>=0;i--)out.push((b>>>i)&1)});return out}"
        "function renderApQr(ssid){if(ssid===lastQrSsid)return;lastQrSsid=ssid;document.getElementById('ap-qr-ssid').textContent=t(ssid);let cv=document.getElementById('ap-qr-canvas'),msg=document.getElementById('ap-qr-msg');if(!cv||!cv.getContext){msg.textContent='Canvas nao suportado neste navegador';return}let bytes=utf8(wifiQrPayload(ssid));if(bytes.length>108){msg.textContent='SSID grande demais para QR';return}let n=37,m=Array.from({length:n},()=>Array(n).fill(null)),f=Array.from({length:n},()=>Array(n).fill(false));function set(x,y,v){if(x>=0&&x<n&&y>=0&&y<n){m[y][x]=v;f[y][x]=true}}function finder(x,y){for(let dy=-1;dy<8;dy++)for(let dx=-1;dx<8;dx++)set(x+dx,y+dy,false);for(let dy=0;dy<7;dy++)for(let dx=0;dx<7;dx++)set(x+dx,y+dy,dx==0||dx==6||dy==0||dy==6||(dx>=2&&dx<=4&&dy>=2&&dy<=4))}finder(0,0);finder(n-7,0);finder(0,n-7);for(let i=8;i<n-8;i++){set(6,i,i%%2==0);set(i,6,i%%2==0)}for(let dy=-2;dy<=2;dy++)for(let dx=-2;dx<=2;dx++)set(30+dx,30+dy,Math.max(Math.abs(dx),Math.abs(dy))!=1);for(let i=0;i<9;i++){set(8,i,false);set(i,8,false)}for(let i=0;i<8;i++){set(n-1-i,8,false);set(8,n-1-i,false)}set(8,n-8,true);let bits=qrBits(bytes),k=0,up=true;for(let x=n-1;x>0;x-=2){if(x==6)x--;for(let v=0;v<n;v++){let y=up?n-1-v:v;for(let dx=0;dx<2;dx++){let xx=x-dx;if(!f[y][xx]){let b=k<bits.length?bits[k++]:0;if((xx+y)%%2==0)b^=1;m[y][xx]=!!b}}}up=!up}let fmt=0x77c4;function gb(i){return ((fmt>>>i)&1)!=0}for(let i=0;i<=5;i++)m[i][8]=gb(i);m[7][8]=gb(6);m[8][8]=gb(7);m[8][7]=gb(8);for(let i=9;i<15;i++)m[8][14-i]=gb(i);for(let i=0;i<8;i++)m[8][n-1-i]=gb(i);for(let i=8;i<15;i++)m[n-15+i][8]=gb(i);let c=cv.getContext('2d'),s=8,q=4;cv.width=cv.height=(n+q*2)*s;c.fillStyle='#fff';c.fillRect(0,0,cv.width,cv.height);c.fillStyle='#000';for(let y=0;y<n;y++)for(let x=0;x<n;x++)if(m[y][x])c.fillRect((x+q)*s,(y+q)*s,s,s);msg.textContent='Aponte a camera para conectar ao AP'}"
        "async function refreshStatus(){try{const r=await fetch('/status');const s=await r.json();"
        "document.getElementById('state').textContent=s.state;"
        "document.getElementById('hostname').textContent=t(s.hostname);"
        "document.getElementById('sta-mac').textContent=t(s.sta_mac);document.getElementById('ap-mac').textContent=t(s.ap_mac);"
        "document.getElementById('chip').textContent=s.chip+' | rev. '+s.chip_revision+' | '+s.chip_cores+' núcleos';"
        "document.getElementById('firmware').textContent=t(s.firmware)+' / ESP-IDF '+t(s.idf);"
        "document.getElementById('flash').textContent=s.flash_bytes?String(s.flash_bytes/1048576)+' MiB':'-';"
        "document.getElementById('internet').textContent=s.internet?'OK':'sem internet';"
        "document.getElementById('internet').className=s.internet?'ok':'bad';"
        "document.getElementById('sta-ssid').textContent=t(s.ssid);document.getElementById('sta-ip').textContent=t(s.sta_ip);"
        "document.getElementById('sta-gw').textContent=t(s.gateway);document.getElementById('sta-dns').textContent=t(s.sta_dns);"
        "document.getElementById('rssi').textContent=s.rssi?String(s.rssi)+' dBm':'-';document.getElementById('nat').textContent=s.napt?'ativo':'inativo';"
        "document.getElementById('uptime').textContent=s.uptime+' s';document.getElementById('heap').textContent=s.heap_free+' bytes';"
        "document.getElementById('ap-current').textContent=s.ap_ssid+' / '+s.ap_ip;document.getElementById('clients-count').textContent=s.client_count;"
        "renderApQr(s.ap_ssid);"
        "const cb=document.getElementById('clients-body');cb.innerHTML='';"
        "if(!s.clients.length){cb.innerHTML='<tr><td colspan=\"2\">Nenhum dispositivo conectado</td></tr>'}else{s.clients.forEach(c=>{const tr=document.createElement('tr');tr.innerHTML='<td></td><td></td>';tr.children[0].textContent=c.mac;tr.children[1].textContent=t(c.ip);const b=document.createElement('button');b.type='button';b.textContent='Copiar MAC';b.onclick=()=>{document.getElementById('mac').value=c.mac};tr.children[0].appendChild(b);cb.appendChild(tr)})}"
        "const lb=document.getElementById('logs');lb.textContent=s.events.map(e=>'['+e.uptime+'s] '+e.message).join('\\n')||'Sem eventos';"
        "}catch(e){}}"
        "async function scanWifi(){const box=document.getElementById('scan-results');box.textContent='Buscando redes...';try{const r=await fetch('/scan');const s=await r.json();"
        "if(!s.ok){box.textContent=s.message||'Falha no scan';return}box.innerHTML='';s.networks.forEach(n=>{const b=document.createElement('button');b.type='button';b.textContent=(n.ssid||'<oculta>')+' ('+n.rssi+' dBm, ch '+n.channel+', '+n.auth+')';b.onclick=()=>{document.getElementById('ssid').value=n.ssid};box.appendChild(b)})"
        "}catch(e){box.textContent='Falha no scan'}}"
        "async function testInternet(){const box=document.getElementById('test-result');box.textContent='Testando...';try{const r=await fetch('/connectivity/test',{method:'POST'});const s=await r.json();"
        "box.textContent='STA: '+(s.sta_connected?'OK':'falhou')+' | Ping: '+(s.ping_ok?'OK':'falhou')+' | DNS: '+(s.dns_ok?'OK':'falhou')+' | HTTP: '+(s.http_ok?'OK':'falhou')+'\\n'+s.message;"
        "}catch(e){box.textContent='Falha ao testar'}}"
        "setInterval(refreshStatus,3000);window.addEventListener('load',refreshStatus);"
        "</script></head><body><main>"
        "<h1>MaskLink ESP32</h1>"
        "<section><h2>Dispositivo</h2><div class=\"grid\">"
        "<div class=\"kv\"><b>Nome na rede externa</b><span id=\"hostname\">-</span></div>"
        "<div class=\"kv\"><b>MAC da rede externa</b><span id=\"sta-mac\">-</span></div>"
        "<div class=\"kv\"><b>MAC do ponto de acesso</b><span id=\"ap-mac\">-</span></div>"
        "<div class=\"kv\"><b>Chip</b><span id=\"chip\">-</span></div>"
        "<div class=\"kv\"><b>Firmware</b><span id=\"firmware\">-</span></div>"
        "<div class=\"kv\"><b>Flash</b><span id=\"flash\">-</span></div>"
        "</div></section>"
        "<section><h2>Status</h2><div class=\"grid\">"
        "<div class=\"kv\"><b>Estado STA</b><span id=\"state\">-</span></div>"
        "<div class=\"kv\"><b>Internet</b><span id=\"internet\">-</span></div>"
        "<div class=\"kv\"><b>Rede externa</b><span id=\"sta-ssid\">-</span></div>"
        "<div class=\"kv\"><b>IP STA</b><span id=\"sta-ip\">-</span></div>"
        "<div class=\"kv\"><b>Gateway STA</b><span id=\"sta-gw\">-</span></div>"
        "<div class=\"kv\"><b>DNS STA</b><span id=\"sta-dns\">-</span></div>"
        "<div class=\"kv\"><b>RSSI</b><span id=\"rssi\">-</span><div class=\"rssi-ref\">-30 a -55 bom; -56 a -65 aceitavel; -66 a -70 degrada; -71 a -80 ruim; abaixo de -80 instavel</div></div>"
        "<div class=\"kv\"><b>NAT</b><span id=\"nat\">-</span></div>"
        "<div class=\"kv\"><b>Uptime</b><span id=\"uptime\">-</span></div>"
        "<div class=\"kv\"><b>Heap livre</b><span id=\"heap\">-</span></div>"
        "<div class=\"kv\"><b>AP atual</b><span id=\"ap-current\">-</span></div>"
        "<div class=\"kv\"><b>Clientes AP</b><span id=\"clients-count\">-</span></div>"
        "</div></section>"
        "<section><h2>Rede externa</h2>"
        "<form method=\"post\" action=\"/save\">"
        "<label for=\"ssid\">SSID</label><input id=\"ssid\" name=\"ssid\" maxlength=\"32\" value=\"%s\" required>"
        "<label for=\"password\">Senha</label><input id=\"password\" name=\"password\" type=\"password\" maxlength=\"64\" autocomplete=\"new-password\">"
        "<p class=\"muted\">Deixe em branco para usar a senha já salva para a mesma rede.</p>"
        "<label><input type=\"checkbox\" name=\"open_network\" value=\"1\"> Rede sem senha</label>"
        "<button type=\"submit\">Salvar e conectar</button>"
        "</form>"
        "<button type=\"button\" class=\"secondary inline\" onclick=\"scanWifi()\">Buscar redes</button><div id=\"scan-results\" class=\"muted\"></div>"
        "</section>"
        "<section><h2>AP do ESP32</h2>"
        "<form method=\"post\" action=\"/ap-config\">"
        "<label for=\"ap_ssid\">SSID do AP</label><input id=\"ap_ssid\" name=\"ap_ssid\" maxlength=\"32\" value=\"%s\" required>"
        "<label for=\"ap_max_clients\">Máximo de clientes</label><input id=\"ap_max_clients\" name=\"ap_max_clients\" type=\"number\" min=\"1\" max=\"10\" value=\"%u\" required>"
        "<label for=\"ap_ip\">IP do AP</label><input id=\"ap_ip\" name=\"ap_ip\" maxlength=\"15\" value=\"%s\" required>"
        "<label for=\"dhcp_start\">DHCP inicio</label><input id=\"dhcp_start\" name=\"dhcp_start\" maxlength=\"15\" value=\"%s\" required>"
        "<label for=\"dhcp_end\">DHCP fim</label><input id=\"dhcp_end\" name=\"dhcp_end\" maxlength=\"15\" value=\"%s\" required>"
        "<button type=\"submit\">Salvar AP e reiniciar</button>"
        "</form><p class=\"muted\">Mudanças no AP são aplicadas após reiniciar.</p>"
        "</section>"
        "<section><h2>Conectar ao AP</h2><div class=\"qrbox\"><canvas id=\"ap-qr-canvas\" width=\"1\" height=\"1\"></canvas><div><div class=\"kv\"><b>SSID</b><span id=\"ap-qr-ssid\">%s</span></div><div class=\"kv\"><b>Senha</b><span id=\"ap-qr-password\">%s</span></div><p id=\"ap-qr-msg\" class=\"muted\">Carregando QR Code...</p></div></div></section>"
        "<section><h2>DNS dos clientes do AP</h2>"
        "<form method=\"post\" action=\"/dns\"><label for=\"dns\">DNS</label><input id=\"dns\" name=\"dns\" maxlength=\"15\" value=\"%s\" required><button type=\"submit\">Salvar DNS</button></form>"
        "<form method=\"post\" action=\"/dns/reset\"><button class=\"secondary\" type=\"submit\">Resetar DNS para 8.8.8.8</button></form>"
        "</section>"
        "<section><h2>MAC da rede externa</h2>"
        "<p>Ao copiar o MAC, desconecte o aparelho original da rede externa para evitar conflito.</p>"
        "<form method=\"post\" action=\"/sta-mac\">"
        "<label for=\"mac\">MAC manual ou de dispositivo conectado</label>"
        "<input id=\"mac\" name=\"mac\" placeholder=\"AA:BB:CC:DD:EE:FF\" maxlength=\"17\">"
        "<button name=\"action\" value=\"manual\">Usar MAC</button>"
        "<button name=\"action\" value=\"random\" class=\"secondary\">Gerar MAC aleatório</button>"
        "<button name=\"action\" value=\"private\" class=\"secondary\">Voltar ao MAC privado</button>"
        "</form><p class=\"muted\">A mudança reinicia o MaskLink. O MAC do aparelho pode variar entre redes.</p></section>"
        "<section><h2>Dispositivos conectados</h2><table><thead><tr><th>MAC</th><th>IP</th></tr></thead><tbody id=\"clients-body\"><tr><td colspan=\"2\">Carregando...</td></tr></tbody></table></section>"
        "<section><h2>Teste de internet</h2><button type=\"button\" onclick=\"testInternet()\">Testar conexao</button><pre id=\"test-result\">Aguardando teste</pre></section>"
        "<section><h2>Logs</h2><pre id=\"logs\">Carregando...</pre></section>"
        "<section class=\"actions\"><h2>Ações</h2>"
        "%s"
        "<form method=\"post\" action=\"/reboot\"><button class=\"secondary inline\" type=\"submit\">Reiniciar ESP32</button></form>"
        "<form method=\"post\" action=\"/factory-reset\"><button class=\"danger inline\" type=\"submit\">Resetar tudo para padrão</button></form>"
        "</section>"
        "</main></body></html>",
        ssid_html,
        ap_ssid_html,
        status.ap_config.ap_max_clients,
        ap_ip_html,
        dhcp_start_html,
        dhcp_end_html,
        ap_ssid_html,
        ap_password_html,
        dns_html,
        status.sta_configured
            ? "<form method=\"post\" action=\"/forget\"><button class=\"danger inline\" type=\"submit\">Esquecer Wi-Fi externo</button></form>"
            : "");

    if (written < 0 || written >= (int)page_size) {
        free(page);
        ESP_LOGE(TAG, "Página excedeu o buffer");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Página muito grande");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    esp_err_t err = httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
    free(page);
    return err;
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    wifi_manager_status_t status;
    wifi_manager_ap_client_t clients[WIFI_MANAGER_AP_CLIENT_LIMIT];
    event_log_entry_t events[EVENT_LOG_MAX_ENTRIES];
    char ssid_json[STORAGE_WIFI_SSID_MAX_LEN * 2];
    char dns_json[STORAGE_DNS_SERVER_MAX_LEN * 2];
    char ap_ssid_json[APP_CONFIG_AP_SSID_MAX_LEN * 2];
    size_t offset = 0;

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash_bytes = 0;
    if (esp_flash_get_size(NULL, &flash_bytes) != ESP_OK) {
        flash_bytes = 0;
    }
    const esp_app_desc_t *app = esp_app_get_description();
    char firmware_json[sizeof(app->version) * 2];
    char idf_json[sizeof(app->idf_ver) * 2];
    json_escape(firmware_json, sizeof(firmware_json), app->version);
    json_escape(idf_json, sizeof(idf_json), app->idf_ver);

    wifi_manager_get_status(&status);
    size_t client_count = wifi_manager_get_ap_clients(clients, WIFI_MANAGER_AP_CLIENT_LIMIT);
    size_t event_count = event_log_get_entries(events, EVENT_LOG_MAX_ENTRIES);
    json_escape(ssid_json, sizeof(ssid_json), status.ssid);
    json_escape(dns_json, sizeof(dns_json), status.dns_server);
    json_escape(ap_ssid_json, sizeof(ap_ssid_json), status.ap_config.ap_ssid);

    char *response = calloc(1, 9000);
    if (response == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Sem memória");
        return ESP_FAIL;
    }
    size_t response_size = 9000;

#define APPEND_JSON(...)                                                                            \
    do {                                                                                            \
        if (offset < response_size) {                                                               \
            int n = snprintf(response + offset, response_size - offset, __VA_ARGS__);                \
            if (n > 0) {                                                                            \
                offset += (size_t)n;                                                                \
            }                                                                                       \
        }                                                                                           \
    } while (0)

    APPEND_JSON("{\"state\":\"%s\",\"sta_configured\":%s,\"ssid\":\"%s\",\"sta_ip\":\"%s\",",
                wifi_manager_state_to_text(status.sta_state),
                status.sta_configured ? "true" : "false",
                ssid_json,
                status.ip);
    APPEND_JSON("\"gateway\":\"%s\",\"sta_dns\":\"%s\",\"rssi\":%d,\"napt\":%s,\"internet\":%s,",
                status.gateway,
                status.sta_dns,
                status.rssi,
                status.napt_enabled ? "true" : "false",
                connectivity_is_internet_ok() ? "true" : "false");
    APPEND_JSON("\"dns\":\"%s\",\"uptime\":%llu,\"heap_free\":%u,",
                dns_json,
                (unsigned long long)(esp_timer_get_time() / 1000000ULL),
                (unsigned)esp_get_free_heap_size());
    APPEND_JSON("\"ap_ssid\":\"%s\",\"ap_ip\":\"%s\",\"dhcp_start\":\"%s\",\"dhcp_end\":\"%s\",\"ap_max_clients\":%u,",
                ap_ssid_json,
                status.ap_config.ap_ip,
                status.ap_config.dhcp_start,
                status.ap_config.dhcp_end,
                status.ap_config.ap_max_clients);
    APPEND_JSON("\"hostname\":\"%s\",\"sta_mac\":\"%s\",\"ap_mac\":\"%s\",",
                WIFI_MANAGER_STA_HOSTNAME, status.sta_mac, status.ap_mac);
    APPEND_JSON("\"chip\":\"ESP32\",\"chip_revision\":\"%u.%u\",\"chip_cores\":%u,\"flash_bytes\":%lu,",
                chip.revision / 100U, chip.revision % 100U, (unsigned)chip.cores, (unsigned long)flash_bytes);
    APPEND_JSON("\"firmware\":\"%s\",\"idf\":\"%s\",", firmware_json, idf_json);
    APPEND_JSON("\"client_count\":%u,\"clients\":[", (unsigned)client_count);
    for (size_t i = 0; i < client_count; i++) {
        APPEND_JSON("%s{\"mac\":\"%s\",\"ip\":\"%s\"}", i == 0 ? "" : ",", clients[i].mac, clients[i].ip);
    }
    APPEND_JSON("],\"events\":[");
    for (size_t i = 0; i < event_count; i++) {
        char message_json[EVENT_LOG_MESSAGE_MAX_LEN * 2];
        json_escape(message_json, sizeof(message_json), events[i].message);
        APPEND_JSON("%s{\"uptime\":%lu,\"message\":\"%s\"}",
                    i == 0 ? "" : ",",
                    events[i].uptime_s,
                    message_json);
    }
    APPEND_JSON("]}");

#undef APPEND_JSON

    if (offset >= response_size) {
        response[response_size - 1] = '\0';
    }

    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
    free(response);
    return err;
}

static esp_err_t scan_get_handler(httpd_req_t *req)
{
    wifi_manager_scan_result_t networks[WIFI_MANAGER_SCAN_MAX_RESULTS];
    uint16_t count = 0;
    char *response = calloc(1, 4200);
    if (response == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Sem memoria");
        return ESP_FAIL;
    }

    esp_err_t scan_err = wifi_manager_scan_networks(networks, WIFI_MANAGER_SCAN_MAX_RESULTS, &count);
    size_t offset = 0;
    if (scan_err != ESP_OK) {
        snprintf(response,
                 4200,
                 "{\"ok\":false,\"message\":\"Falha no scan: %s\",\"networks\":[]}",
                 esp_err_to_name(scan_err));
    } else {
        offset += snprintf(response + offset, 4200 - offset, "{\"ok\":true,\"networks\":[");
        for (uint16_t i = 0; i < count && offset < 4200; i++) {
            char ssid_json[70];
            json_escape(ssid_json, sizeof(ssid_json), networks[i].ssid);
            offset += snprintf(response + offset,
                               4200 - offset,
                               "%s{\"ssid\":\"%s\",\"rssi\":%d,\"channel\":%u,\"auth\":\"%s\"}",
                               i == 0 ? "" : ",",
                               ssid_json,
                               networks[i].rssi,
                               networks[i].channel,
                               networks[i].authmode);
        }
        snprintf(response + offset, 4200 - offset, "]}");
    }

    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
    free(response);
    return err;
}

static esp_err_t connectivity_test_post_handler(httpd_req_t *req)
{
    (void)req;
    connectivity_test_result_t result;
    esp_err_t err = connectivity_run_manual_test(&result);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Falha ao testar");
        return ESP_FAIL;
    }

    char message_json[160];
    char response[360];
    json_escape(message_json, sizeof(message_json), result.message);
    snprintf(response,
             sizeof(response),
             "{\"sta_connected\":%s,\"ping_ok\":%s,\"dns_ok\":%s,\"http_ok\":%s,\"internet_ok\":%s,\"message\":\"%s\"}",
             result.sta_connected ? "true" : "false",
             result.ping_ok ? "true" : "false",
             result.dns_ok ? "true" : "false",
             result.http_ok ? "true" : "false",
             result.internet_ok ? "true" : "false",
             message_json);

    event_log_add("Teste manual de internet: %s", result.message);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, response);
}

static esp_err_t save_post_handler(httpd_req_t *req)
{
    char *body = NULL;
    esp_err_t err = read_request_body(req, 512, &body);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Formulario invalido");
        return ESP_FAIL;
    }

    char ssid[STORAGE_WIFI_SSID_MAX_LEN];
    char password[STORAGE_WIFI_PASSWORD_MAX_LEN];
    bool open_network;
    bool valid = parse_sta_form(body, ssid, sizeof(ssid), password, sizeof(password), &open_network);
    free(body);

    if (!valid) {
        ESP_LOGE(TAG, "Formulario sem SSID valido");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID obrigatorio");
        return ESP_FAIL;
    }

    if (open_network) {
        password[0] = '\0';
    } else if (password[0] == '\0') {
        char saved_ssid[STORAGE_WIFI_SSID_MAX_LEN];
        err = storage_load_wifi_credentials(saved_ssid, sizeof(saved_ssid), password, sizeof(password));
        if (err != ESP_OK || strcmp(saved_ssid, ssid) != 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Informe a senha ou selecione Rede sem senha");
            return ESP_FAIL;
        }
    }

    status_led_set_state(STATUS_LED_SAVING);
    ESP_LOGI(TAG, "Recebido Wi-Fi externo: ssid='%s'", ssid);
    event_log_add("Wi-Fi externo salvo via web: %s", ssid);
    err = storage_save_wifi_credentials(ssid, password);
    if (err == ESP_OK) {
        err = wifi_manager_connect_to(ssid, password);
    }
    if (err != ESP_OK) {
        status_led_set_state(STATUS_LED_ERROR);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Falha ao salvar ou conectar");
        return ESP_FAIL;
    }

    return redirect_home(req, "Credenciais salvas");
}

static esp_err_t dns_post_handler(httpd_req_t *req)
{
    char *body = NULL;
    esp_err_t err = read_request_body(req, 128, &body);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Formulario DNS invalido");
        return ESP_FAIL;
    }

    char dns_server[STORAGE_DNS_SERVER_MAX_LEN];
    bool valid = parse_form_value(body, "dns", dns_server, sizeof(dns_server));
    free(body);
    if (!valid) {
        ESP_LOGE(TAG, "Formulario DNS sem valor valido");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "DNS obrigatorio");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Recebido novo DNS via web: %s", dns_server);
    event_log_add("Novo DNS recebido via web: %s", dns_server);
    err = wifi_manager_set_dns_server(dns_server);
    if (err == ESP_OK) {
        err = storage_save_dns_server(dns_server);
    }
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "DNS invalido ou falha ao salvar");
        return ESP_FAIL;
    }

    return redirect_home(req, "DNS salvo");
}

static esp_err_t dns_reset_post_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, "Requisicao para resetar DNS");
    event_log_add("Reset de DNS solicitado");

    esp_err_t err = storage_reset_dns_server();
    if (err == ESP_OK) {
        err = wifi_manager_reset_dns_server();
    }
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Falha ao resetar DNS");
        return ESP_FAIL;
    }

    return redirect_home(req, "DNS resetado");
}

static esp_err_t forget_post_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, "Requisicao para esquecer credenciais Wi-Fi");
    event_log_add("Esquecer Wi-Fi externo solicitado");

    esp_err_t err = storage_forget_wifi_credentials();
    if (err == ESP_OK) {
        err = wifi_manager_forget_sta();
    }
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Falha ao esquecer credenciais");
        return ESP_FAIL;
    }

    return redirect_home(req, "Credenciais apagadas");
}

static esp_err_t ap_config_post_handler(httpd_req_t *req)
{
    char *body = NULL;
    esp_err_t err = read_request_body(req, 512, &body);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Formulario AP invalido");
        return ESP_FAIL;
    }

    app_config_t config;
    bool valid = parse_ap_form(body, &config);
    free(body);
    if (!valid) {
        ESP_LOGE(TAG, "Config AP invalida recebida");
        event_log_add("Config AP invalida rejeitada");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Config AP invalida");
        return ESP_FAIL;
    }

    status_led_set_state(STATUS_LED_SAVING);
    err = app_config_save_ap(&config);
    if (err != ESP_OK) {
        status_led_set_state(STATUS_LED_ERROR);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Falha ao salvar config AP");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Config AP salva via web; reinicio agendado");
    event_log_add("Config AP salva; reiniciando para aplicar");
    schedule_reboot(1000);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_sendstr(req, "<!doctype html><html><body><h1>Reiniciando</h1><p>Config AP salva.</p></body></html>");
}

static esp_err_t sta_mac_post_handler(httpd_req_t *req)
{
    char *body = NULL;
    if (read_request_body(req, 256, &body) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Formulario invalido");
        return ESP_FAIL;
    }

    char action[16] = "";
    char value[32] = "";
    char *saveptr = NULL;
    for (char *pair = strtok_r(body, "&", &saveptr); pair != NULL; pair = strtok_r(NULL, "&", &saveptr)) {
        char *equals = strchr(pair, '=');
        if (equals == NULL) continue;
        *equals++ = '\\0';
        if (strcmp(pair, "action") == 0) url_decode(action, sizeof(action), equals);
        if (strcmp(pair, "mac") == 0) url_decode(value, sizeof(value), equals);
    }
    free(body);

    uint8_t mac[STORAGE_WIFI_MAC_LEN];
    const uint8_t *selected = mac;
    if (strcmp(action, "private") == 0) {
        selected = NULL;
    } else if (strcmp(action, "random") == 0) {
        esp_fill_random(mac, sizeof(mac));
        mac[0] = (mac[0] & 0xfc) | 0x02;
    } else if (strcmp(action, "manual") == 0) {
        unsigned int parts[6];
        char extra;
        bool valid_format = strlen(value) == 17;
        for (size_t i = 0; valid_format && i < 17; i++) {
            valid_format = (i % 3 == 2) ? value[i] == ':' : isxdigit((unsigned char)value[i]);
        }
        if (!valid_format ||
            sscanf(value, "%2x:%2x:%2x:%2x:%2x:%2x%c", &parts[0], &parts[1], &parts[2],
                   &parts[3], &parts[4], &parts[5], &extra) != 6) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "MAC invalido");
            return ESP_FAIL;
        }
        for (size_t i = 0; i < sizeof(mac); i++) mac[i] = (uint8_t)parts[i];
        if ((mac[0] & 1) || !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5])) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "MAC deve ser unicast e nao nulo");
            return ESP_FAIL;
        }
        uint8_t ap_mac[6];
        if (esp_wifi_get_mac(WIFI_IF_AP, ap_mac) != ESP_OK || memcmp(mac, ap_mac, sizeof(mac)) == 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "MAC invalido para STA");
            return ESP_FAIL;
        }
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Acao invalida");
        return ESP_FAIL;
    }

    if (storage_set_active_mac(selected) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Falha ao salvar MAC");
        return ESP_FAIL;
    }
    schedule_reboot(1000);
    return httpd_resp_sendstr(req, "MAC salvo. Reiniciando.");
}

static esp_err_t reboot_post_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, "Reboot solicitado pela interface web");
    event_log_add("Reboot solicitado pela web");
    status_led_set_state(STATUS_LED_SAVING);
    schedule_reboot(800);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_sendstr(req, "<!doctype html><html><body><h1>Reiniciando</h1></body></html>");
}

static esp_err_t factory_reset_post_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, "Reset geral solicitado pela interface web");
    event_log_add("Reset geral solicitado");
    status_led_set_state(STATUS_LED_FACTORY_RESET);

    esp_err_t err = app_config_reset_all();
    if (err != ESP_OK) {
        status_led_set_state(STATUS_LED_ERROR);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Falha ao resetar configuracoes");
        return ESP_FAIL;
    }

    event_log_clear();
    event_log_add("Configurações resetadas; reiniciando");
    schedule_reboot(5500);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_sendstr(req, "<!doctype html><html><body><h1>Resetando</h1><p>Voltando para os padroes.</p></body></html>");
}

static esp_err_t captive_redirect_handler(httpd_req_t *req)
{
    wifi_manager_status_t status;
    wifi_manager_get_status(&status);
    char location[48];
    snprintf(location, sizeof(location), "http://%s/", status.ap_config.ap_ip);

    ESP_LOGI(TAG, "Redirecionando captive portal: %s -> %s", req->uri, location);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    return httpd_resp_sendstr(req, "Redirecionando para configuracao");
}

static esp_err_t open_ap_connection(httpd_handle_t server, int sockfd)
{
    (void)server;
    struct sockaddr_storage address;
    socklen_t length = sizeof(address);
    if (getsockname(sockfd, (struct sockaddr *)&address, &length) != 0) {
        return ESP_FAIL;
    }

    if (address.ss_family == AF_INET) {
        const struct sockaddr_in *ipv4 = (const struct sockaddr_in *)&address;
        return ipv4->sin_addr.s_addr == s_ap_address.s_addr ? ESP_OK : ESP_FAIL;
    }

#if CONFIG_LWIP_IPV6
    if (address.ss_family == AF_INET6) {
        const struct sockaddr_in6 *ipv6 = (const struct sockaddr_in6 *)&address;
        if (IN6_IS_ADDR_V4MAPPED(&ipv6->sin6_addr) &&
            memcmp(&ipv6->sin6_addr.s6_addr[12], &s_ap_address.s_addr, sizeof(s_ap_address.s_addr)) == 0) {
            return ESP_OK;
        }
    }
#endif

    return ESP_FAIL;
}

esp_err_t web_config_start(void)
{
    wifi_manager_status_t status;
    wifi_manager_get_status(&status);
    if (inet_pton(AF_INET, status.ap_config.ap_ip, &s_ap_address) != 1) {
        return ESP_ERR_INVALID_ARG;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.lru_purge_enable = true;
    config.open_fn = open_ap_connection;
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.stack_size = 8192;
    config.max_uri_handlers = 16;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao iniciar servidor HTTP: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t handlers[] = {
        { .uri = "/", .method = HTTP_GET, .handler = index_get_handler, .user_ctx = NULL },
        { .uri = "/status", .method = HTTP_GET, .handler = status_get_handler, .user_ctx = NULL },
        { .uri = "/scan", .method = HTTP_GET, .handler = scan_get_handler, .user_ctx = NULL },
        { .uri = "/connectivity/test", .method = HTTP_POST, .handler = connectivity_test_post_handler, .user_ctx = NULL },
        { .uri = "/save", .method = HTTP_POST, .handler = save_post_handler, .user_ctx = NULL },
        { .uri = "/forget", .method = HTTP_POST, .handler = forget_post_handler, .user_ctx = NULL },
        { .uri = "/dns", .method = HTTP_POST, .handler = dns_post_handler, .user_ctx = NULL },
        { .uri = "/dns/reset", .method = HTTP_POST, .handler = dns_reset_post_handler, .user_ctx = NULL },
        { .uri = "/sta-mac", .method = HTTP_POST, .handler = sta_mac_post_handler, .user_ctx = NULL },
        { .uri = "/ap-config", .method = HTTP_POST, .handler = ap_config_post_handler, .user_ctx = NULL },
        { .uri = "/reboot", .method = HTTP_POST, .handler = reboot_post_handler, .user_ctx = NULL },
        { .uri = "/factory-reset", .method = HTTP_POST, .handler = factory_reset_post_handler, .user_ctx = NULL },
        { .uri = "/*", .method = HTTP_GET, .handler = captive_redirect_handler, .user_ctx = NULL },
    };

    for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); i++) {
        ESP_ERROR_CHECK(httpd_register_uri_handler(s_server, &handlers[i]));
    }

    ESP_LOGI(TAG,
             "Servidor web iniciado em http://%s com endpoints /status, /scan e /connectivity/test",
             status.ap_config.ap_ip);
    event_log_add("Servidor web iniciado");
    return ESP_OK;
}
