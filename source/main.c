// DSimmich: upload DSi Camera photos from SD card to a self-hosted Immich.
//
// First setup uses a pairing code: the app serves a setup page on the LAN,
// the user opens it on a phone (QR code on the bottom screen), enters their
// Immich server and login, and the app creates its own upload-only API key.
// The password is never stored. After that, press A to sync new photos.
//
// Plain HTTP on the LAN only. The DSi cannot do modern TLS in practice, so
// the Immich server must be reachable over http:// on the local network.

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <fat.h>
#include <nds.h>
#include <dswifi9.h>

#include "qrcodegen.h"
#include "ui.h"
#include "tjpgd.h"

#define CONFIG_DIR "sd:/dsimmich"
#define CONFIG_PATH CONFIG_DIR "/config.txt"
#define UPLOADED_PATH CONFIG_DIR "/uploaded.txt"
#define PHOTO_ROOT_SD "sd:/DCIM"
#define PHOTO_ROOT_NAND "nand2:/photo/DCIM"

// Photo source: SD card DCIM, or system memory (NAND photo partition).
static bool source_nand = false;
static bool nand_ok = false;

static const char *photo_root(void)
{
    return source_nand ? PHOTO_ROOT_NAND : PHOTO_ROOT_SD;
}
#define MAX_PHOTOS 512
#define PATH_LEN 256


static char cfg_server[192] = "";
static char cfg_api_key[160] = "";

// ---------------------------------------------------------------- utilities

static void wait_vblank(void)
{
    cothread_yield_irq(IRQ_VBLANK);
}

static bool ends_with_jpg(const char *name)
{
    size_t n = strlen(name);
    if (n < 4)
        return false;
    const char *ext = name + n - 4;
    if (strcasecmp(ext, ".jpg") == 0)
        return true;
    if (n >= 5 && strcasecmp(name + n - 5, ".jpeg") == 0)
        return true;
    return false;
}

static void trim_newline(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' '))
        s[--n] = '\0';
}

// ------------------------------------------------------------------- config

static bool load_config(void)
{
    cfg_server[0] = '\0';
    cfg_api_key[0] = '\0';

    FILE *f = fopen(CONFIG_PATH, "r");
    if (f == NULL)
        return false;

    char line[384];
    while (fgets(line, sizeof(line), f) != NULL)
    {
        trim_newline(line);
        if (strncmp(line, "server=", 7) == 0)
            snprintf(cfg_server, sizeof(cfg_server), "%s", line + 7);
        else if (strncmp(line, "api_key=", 8) == 0)
            snprintf(cfg_api_key, sizeof(cfg_api_key), "%s", line + 8);
        else if (strncmp(line, "source=", 7) == 0)
            source_nand = strcmp(line + 7, "nand") == 0;
    }
    fclose(f);
    return cfg_server[0] != '\0' && cfg_api_key[0] != '\0';
}

static bool save_config(void)
{
    mkdir(CONFIG_DIR, 0777);
    FILE *f = fopen(CONFIG_PATH, "w");
    if (f == NULL)
        return false;
    fprintf(f, "server=%s\napi_key=%s\nsource=%s\n", cfg_server, cfg_api_key,
            source_nand ? "nand" : "sd");
    fclose(f);
    return true;
}

// --------------------------------------------------------------- photo scan

static char photo_paths[MAX_PHOTOS][PATH_LEN];
static int photo_count = 0;

static void scan_dir(const char *path, int depth)
{
    if (depth > 4 || photo_count >= MAX_PHOTOS)
        return;

    DIR *dir = opendir(path);
    if (dir == NULL)
        return;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL)
    {
        if (ent->d_name[0] == '.')
            continue;

        char full[PATH_LEN];
        snprintf(full, sizeof(full), "%s/%s", path, ent->d_name);

        if (ent->d_type == DT_DIR)
        {
            scan_dir(full, depth + 1);
        }
        else if (ends_with_jpg(ent->d_name) && photo_count < MAX_PHOTOS)
        {
            snprintf(photo_paths[photo_count], PATH_LEN, "%s", full);
            photo_count++;
        }
    }
    closedir(dir);
}

static bool already_uploaded(const char *path, long size)
{
    FILE *f = fopen(UPLOADED_PATH, "r");
    if (f == NULL)
        return false;

    char want[PATH_LEN + 32];
    snprintf(want, sizeof(want), "%s|%ld", path, size);

    char line[PATH_LEN + 32];
    bool found = false;
    while (fgets(line, sizeof(line), f) != NULL)
    {
        trim_newline(line);
        if (strcmp(line, want) == 0)
        {
            found = true;
            break;
        }
    }
    fclose(f);
    return found;
}

static void mark_uploaded(const char *path, long size)
{
    mkdir(CONFIG_DIR, 0777);
    FILE *f = fopen(UPLOADED_PATH, "a");
    if (f == NULL)
        return;
    fprintf(f, "%s|%ld\n", path, size);
    fclose(f);
}


// Case-insensitive substring search (strcasestr is not in picolibc).
static char *find_ci(char *haystack, const char *needle)
{
    size_t n = strlen(needle);
    for (char *p = haystack; *p != '\0'; p++)
        if (strncasecmp(p, needle, n) == 0)
            return p;
    return NULL;
}

// ---------------------------------------------------------------- HTTP core

typedef struct {
    char host[128];
    int port;
    char base[96]; // path prefix, no trailing slash, may be empty
} Server;

// Parses http://host[:port][/base]. Returns false for https or bad input.
static bool parse_server(const char *url, Server *out)
{
    if (strncmp(url, "https://", 8) == 0)
        return false;
    const char *p = strncmp(url, "http://", 7) == 0 ? url + 7 : url;

    const char *slash = strchr(p, '/');
    const char *colon = strchr(p, ':');
    if (colon != NULL && slash != NULL && colon > slash)
        colon = NULL;

    size_t host_len;
    out->port = 2283;
    if (colon != NULL)
    {
        host_len = colon - p;
        out->port = atoi(colon + 1);
        if (out->port <= 0 || out->port > 65535)
            return false;
    }
    else if (slash != NULL)
    {
        host_len = slash - p;
    }
    else
    {
        host_len = strlen(p);
    }

    if (host_len == 0 || host_len >= sizeof(out->host))
        return false;
    memcpy(out->host, p, host_len);
    out->host[host_len] = '\0';

    out->base[0] = '\0';
    if (slash != NULL)
    {
        snprintf(out->base, sizeof(out->base), "%s", slash);
        size_t n = strlen(out->base);
        while (n > 0 && out->base[n - 1] == '/')
            out->base[--n] = '\0';
    }
    return true;
}

static int connect_server(const Server *srv)
{
    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%d", srv->port);

    struct addrinfo hint = {0};
    hint.ai_family = AF_INET;
    hint.ai_socktype = SOCK_STREAM;

    struct addrinfo *result = NULL;
    if (getaddrinfo(srv->host, port_str, &hint, &result) != 0)
        return -1;

    int sfd = -1;
    for (struct addrinfo *rp = result; rp != NULL; rp = rp->ai_next)
    {
        sfd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (sfd == -1)
            continue;
        if (connect(sfd, rp->ai_addr, rp->ai_addrlen) == 0)
            break;
        close(sfd);
        sfd = -1;
    }
    freeaddrinfo(result);
    return sfd;
}

static bool send_all(int sfd, const void *data, size_t len)
{
    const char *p = (const char *)data;
    while (len > 0)
    {
        int sent = send(sfd, p, len, 0);
        if (sent <= 0)
            return false;
        p += sent;
        len -= sent;
    }
    return true;
}

static bool send_str(int sfd, const char *s)
{
    return send_all(sfd, s, strlen(s));
}

// Reads a full HTTP response into buf (NUL-terminated). Returns status code
// or -1. Stops at Content-Length or connection close, with a frame timeout.
static int read_response(int sfd, char *buf, size_t buf_size)
{
    int opt = 1;
    ioctl(sfd, FIONBIO, (char *)&opt);

    size_t used = 0;
    buf[0] = '\0';
    int idle_frames = 0;

    while (used + 1 < buf_size)
    {
        int n = recv(sfd, buf + used, buf_size - used - 1, 0);
        if (n > 0)
        {
            used += n;
            buf[used] = '\0';
            idle_frames = 0;

            // Complete once headers plus Content-Length body arrived.
            char *hdr_end = strstr(buf, "\r\n\r\n");
            if (hdr_end != NULL)
            {
                char *cl = find_ci(buf, "Content-Length:");
                if (cl != NULL && cl < hdr_end)
                {
                    long want = strtol(cl + 15, NULL, 10);
                    size_t body_have = used - (hdr_end + 4 - buf);
                    if ((long)body_have >= want)
                        break;
                }
            }
        }
        else if (n == 0)
        {
            break; // closed
        }
        else
        {
            if (++idle_frames > 60 * 20) // 20 seconds with no data
                break;
            wait_vblank();
        }
    }

    int status = -1;
    if (strncmp(buf, "HTTP/", 5) == 0)
    {
        const char *sp = strchr(buf, ' ');
        if (sp != NULL)
            status = atoi(sp + 1);
    }
    return status;
}

// Extracts a JSON string value by key. Simple, no unicode escape handling.
static bool json_string(const char *json, const char *key, char *out, size_t out_size)
{
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(json, pattern);
    if (p == NULL)
        return false;
    p += strlen(pattern);
    p = strchr(p, ':');
    if (p == NULL)
        return false;
    p++;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p != '"')
        return false;
    p++;

    size_t i = 0;
    while (*p != '\0' && *p != '"' && i + 1 < out_size)
    {
        if (*p == '\\' && p[1] != '\0')
            p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
    return i > 0;
}

static void json_escape(const char *in, char *out, size_t out_size)
{
    size_t i = 0;
    for (const char *p = in; *p != '\0' && i + 2 < out_size; p++)
    {
        if (*p == '"' || *p == '\\')
            out[i++] = '\\';
        if ((unsigned char)*p < 0x20)
            continue;
        out[i++] = *p;
    }
    out[i] = '\0';
}

// POSTs JSON, returns status, response in resp.
static int http_post_json(const Server *srv, const char *path, const char *json,
                          const char *bearer, const char *api_key,
                          char *resp, size_t resp_size)
{
    int sfd = connect_server(srv);
    if (sfd < 0)
        return -1;

    char header[1024];
    int n = snprintf(header, sizeof(header),
        "POST %s%s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Content-Type: application/json\r\n"
        "Accept: application/json\r\n"
        "Content-Length: %u\r\n"
        "Connection: close\r\n",
        srv->base, path, srv->host, srv->port, (unsigned)strlen(json));
    if (bearer != NULL)
        n += snprintf(header + n, sizeof(header) - n,
                      "Authorization: Bearer %s\r\n", bearer);
    if (api_key != NULL)
        n += snprintf(header + n, sizeof(header) - n,
                      "x-api-key: %s\r\n", api_key);
    n += snprintf(header + n, sizeof(header) - n, "\r\n");

    int status = -1;
    if (send_all(sfd, header, n) && send_str(sfd, json))
        status = read_response(sfd, resp, resp_size);

    close(sfd);
    return status;
}

// ------------------------------------------------------------- Immich calls

// Logs in and creates an upload-only API key. On success fills cfg_*.
static bool immich_pair_with_login(const char *server_url, const char *email,
                                   const char *password)
{
    Server srv;
    if (!parse_server(server_url, &srv))
    {
        ui_log("Bad server address. Use http://host:2283 form.");
        return false;
    }

    char esc_email[256], esc_pass[256];
    json_escape(email, esc_email, sizeof(esc_email));
    json_escape(password, esc_pass, sizeof(esc_pass));

    char json[640];
    snprintf(json, sizeof(json),
             "{\"email\":\"%s\",\"password\":\"%s\"}", esc_email, esc_pass);

    static char resp[8192];
    ui_log("Logging in...");
    int status = http_post_json(&srv, "/api/auth/login", json, NULL, NULL,
                                resp, sizeof(resp));
    memset(json, 0, sizeof(json));
    memset(esc_pass, 0, sizeof(esc_pass));

    char token[512];
    if (status < 200 || status >= 300 ||
        !json_string(resp, "accessToken", token, sizeof(token)))
    {
        ui_log("Login failed (HTTP %d).", status);
        return false;
    }

    ui_log("Creating API key...");
    const char *key_json =
        "{\"name\":\"DSimmich\",\"permissions\":[\"asset.upload\"]}";
    status = http_post_json(&srv, "/api/api-keys", key_json, token, NULL,
                            resp, sizeof(resp));
    memset(token, 0, sizeof(token));

    char secret[160];
    if (status < 200 || status >= 300 ||
        (!json_string(resp, "secret", secret, sizeof(secret)) &&
         !json_string(resp, "apiKey", secret, sizeof(secret))))
    {
        ui_log("API key creation failed (HTTP %d).", status);
        return false;
    }

    snprintf(cfg_server, sizeof(cfg_server), "%s", server_url);
    snprintf(cfg_api_key, sizeof(cfg_api_key), "%s", secret);
    return save_config();
}

static bool immich_pair_with_key(const char *server_url, const char *api_key)
{
    Server srv;
    if (!parse_server(server_url, &srv))
    {
        ui_log("Bad server address. Use http://host:2283 form.");
        return false;
    }
    snprintf(cfg_server, sizeof(cfg_server), "%s", server_url);
    snprintf(cfg_api_key, sizeof(cfg_api_key), "%s", api_key);
    return save_config();
}

// Uploads one photo. Returns HTTP status or -1.
// Negative returns are stage codes, positive is the HTTP status:
// -1 file, -2 connect, -3 send, -4 no response. Server message, if any,
// lands in last_upload_error.
static char last_upload_error[160] = "";

static const char *upload_error_text(int status)
{
    switch (status)
    {
        case -1: return "file error";
        case -2: return "connect failed";
        case -3: return "send failed";
        case -4: return "no response";
        default: return "server error";
    }
}

static int immich_upload(const Server *srv, const char *path)
{
    last_upload_error[0] = '\0';
    struct stat st;
    if (stat(path, &st) != 0)
        return -1;
    long file_size = (long)st.st_size;

    const char *filename = strrchr(path, '/');
    filename = filename ? filename + 1 : path;

    char created[32];
    struct tm *tmv = gmtime(&st.st_mtime);
    if (tmv != NULL)
        strftime(created, sizeof(created), "%Y-%m-%dT%H:%M:%S.000Z", tmv);
    else
        snprintf(created, sizeof(created), "2000-01-01T00:00:00.000Z");

    char device_asset_id[192];
    snprintf(device_asset_id, sizeof(device_asset_id), "%s-%ld-%ld",
             filename, file_size, (long)st.st_mtime);

    const char *boundary = "----DSimmichBoundary7MA4YWxkTrZu0gW";

    char pre[2048];
    int pre_len = snprintf(pre, sizeof(pre),
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"deviceAssetId\"\r\n\r\n%s\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"deviceId\"\r\n\r\nDSimmich\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"fileCreatedAt\"\r\n\r\n%s\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"fileModifiedAt\"\r\n\r\n%s\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"assetData\"; filename=\"%s\"\r\n"
        "Content-Type: image/jpeg\r\n\r\n",
        boundary, device_asset_id, boundary, boundary, created,
        boundary, created, boundary, filename);

    char post[128];
    int post_len = snprintf(post, sizeof(post), "\r\n--%s--\r\n", boundary);

    long content_length = pre_len + file_size + post_len;

    int sfd = connect_server(srv);
    if (sfd < 0)
        return -2;

    char header[768];
    int header_len = snprintf(header, sizeof(header),
        "POST %s/api/assets HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "x-api-key: %s\r\n"
        "Content-Type: multipart/form-data; boundary=%s\r\n"
        "Content-Length: %ld\r\n"
        "Connection: close\r\n\r\n",
        srv->base, srv->host, srv->port, cfg_api_key, boundary,
        content_length);

    int status = -3;
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        status = -1;
    else if (send_all(sfd, header, header_len) &&
             send_all(sfd, pre, pre_len))
    {
        static unsigned char chunk[4096];
        size_t n;
        bool ok = true;
        while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0)
        {
            if (!send_all(sfd, chunk, n))
            {
                ok = false;
                break;
            }
        }
        if (ok && send_all(sfd, post, post_len))
        {
            static char resp[4096];
            status = read_response(sfd, resp, sizeof(resp));
            if (status < 0)
                status = -4;
            else if (status >= 300)
            {
                const char *body = strstr(resp, "\r\n\r\n");
                if (body != NULL)
                {
                    snprintf(last_upload_error, sizeof(last_upload_error),
                             "%s", body + 4);
                    for (char *c = last_upload_error; *c != '\0'; c++)
                        if (*c == '\n' || *c == '\r')
                            *c = ' ';
                }
            }
        }
    }
    if (f != NULL)
        fclose(f);
    close(sfd);
    return status;
}

// ------------------------------------------------------------------- Wi-Fi

// Wifi_GetIPInfo writes through all four pointers; NULLs data-abort on hardware.
static struct in_addr local_ip(void)
{
    struct in_addr gateway, mask, dns1, dns2;
    return Wifi_GetIPInfo(&gateway, &mask, &dns1, &dns2);
}

// Waits for association after a connect call. Returns 1 connected,
// 0 cannot connect, -1 cancelled.
static int wifi_wait(void)
{
    int old_status = -1;
    for (int frames = 0; frames < 60 * 25; frames++)
    {
        wait_vblank();
        scanKeys();
        if (keysDown() & KEY_B)
            return -1;
        int status = Wifi_AssocStatus();
        if (status != old_status)
        {
            if (status == ASSOCSTATUS_ACQUIRINGDHCP)
                ui_log("Getting IP address...");
            old_status = status;
        }
        if (status == ASSOCSTATUS_ASSOCIATED)
            return 1;
        if (status == ASSOCSTATUS_CANNOTCONNECT)
            return 0;
    }
    return 0;
}

static bool wifi_connect(void)
{
    ui_bottom_hint("B: Cancel");
    Wifi_EnableWifi();

    // AutoConnect grabs the first known AP it finds, which can be a
    // fridge or printer AP saved in a slot. Scan first, then try saved
    // networks strongest-first, secured before open.
    ui_log("Scanning for Wi-Fi...");
    Wifi_ScanMode();
    for (int frames = 0; frames < 60 * 6; frames++)
    {
        wait_vblank();
        scanKeys();
        if (keysDown() & KEY_B)
        {
            ui_log("Cancelled.");
            return false;
        }
    }

    static Wifi_AccessPoint aps[24];
    int count = 0;
    int found = Wifi_GetNumAP();
    for (int i = 0; i < found && count < 24; i++)
    {
        Wifi_AccessPoint ap;
        if (Wifi_GetAPData(i, &ap) != WIFI_RETURN_OK || ap.ssid_len == 0)
            continue;
        if (!(ap.flags & WFLAG_APDATA_CONFIG_IN_WFC))
            continue; // not saved in console settings; never try it
        ap.ssid[ap.ssid_len] = '\0';
        int slot = -1;
        for (int j = 0; j < count; j++)
            if (strcmp(aps[j].ssid, ap.ssid) == 0)
                slot = j;
        if (slot >= 0)
        {
            if (ap.rssi > aps[slot].rssi)
                aps[slot] = ap;
        }
        else
        {
            aps[count++] = ap;
        }
    }
    // Secured first, then strongest signal.
    for (int i = 0; i < count; i++)
        for (int j = i + 1; j < count; j++)
        {
            bool i_open = aps[i].security_type == AP_SECURITY_OPEN;
            bool j_open = aps[j].security_type == AP_SECURITY_OPEN;
            if ((i_open && !j_open) ||
                (i_open == j_open && aps[j].rssi > aps[i].rssi))
            {
                Wifi_AccessPoint tmp = aps[i];
                aps[i] = aps[j];
                aps[j] = tmp;
            }
        }

    int tried = 0;
    for (int i = 0; i < count && tried < 6; i++)
    {
        // Only saved networks can work; ConnectWfcAP fails fast for
        // networks that are not in the console settings.
        ui_log("Trying %s", aps[i].ssid);
        tried++;
        if (Wifi_ConnectWfcAP(&aps[i]) != 0)
            continue;
        int result = wifi_wait();
        if (result < 0)
        {
            ui_log("Cancelled.");
            return false;
        }
        if (result > 0)
        {
            struct in_addr ip = local_ip();
            ui_log("Connected. IP: %s", inet_ntoa(ip));
            return true;
        }
        Wifi_DisconnectAP();
    }

    if (count == 0)
        ui_log("No saved network in range.");
    else
        ui_log("Cannot connect.");
    return false;
}

// ------------------------------------------------------------- pairing page

static const char *setup_page =
    "<!DOCTYPE html><html><head><meta name=\"viewport\" "
    "content=\"width=device-width,initial-scale=1\">"
    "<title>DSimmich setup</title>"
    "<style>body{font-family:sans-serif;margin:2em auto;max-width:26em;"
    "padding:0 1em}label{display:block;margin-top:1em}input{width:100%;"
    "padding:.6em;font-size:1em;box-sizing:border-box}button{margin-top:1.5em;"
    "padding:.8em 2em;font-size:1em}</style></head><body>"
    "<h1>DSimmich setup</h1>"
    "<p>Enter your Immich server and login. The DSi creates its own "
    "upload-only API key. Your password is not stored.</p>"
    "<form method=\"POST\" action=\"/setup\">"
    "<label>Pairing code<input name=\"code\" id=\"code\" inputmode=\"numeric\" "
    "required></label>"
    "<label>Immich server<input name=\"server\" "
    "placeholder=\"http://192.168.1.10:2283\" required></label>"
    "<label>Email<input name=\"email\" type=\"email\"></label>"
    "<label>Password<input name=\"password\" type=\"password\"></label>"
    "<p>Or, for OAuth/2FA accounts, paste an API key instead:</p>"
    "<label>API key<input name=\"apikey\"></label>"
    "<button type=\"submit\">Pair</button></form>"
    "<script>var c=new URLSearchParams(location.search).get('code');"
    "if(c)document.getElementById('code').value=c;</script>"
    "</body></html>";

static void url_decode(char *s)
{
    char *r = s, *w = s;
    while (*r != '\0')
    {
        if (*r == '+')
        {
            *w++ = ' ';
            r++;
        }
        else if (*r == '%' && isxdigit((unsigned char)r[1]) &&
                 isxdigit((unsigned char)r[2]))
        {
            char hex[3] = {r[1], r[2], '\0'};
            *w++ = (char)strtol(hex, NULL, 16);
            r += 3;
        }
        else
        {
            *w++ = *r++;
        }
    }
    *w = '\0';
}

// Finds field=value in a form body, URL-decoded into out.
static bool form_field(const char *body, const char *field, char *out,
                       size_t out_size)
{
    size_t field_len = strlen(field);
    const char *p = body;
    while (p != NULL && *p != '\0')
    {
        if (strncmp(p, field, field_len) == 0 && p[field_len] == '=')
        {
            p += field_len + 1;
            size_t i = 0;
            while (*p != '\0' && *p != '&' && i + 1 < out_size)
                out[i++] = *p++;
            out[i] = '\0';
            url_decode(out);
            return true;
        }
        p = strchr(p, '&');
        if (p != NULL)
            p++;
    }
    out[0] = '\0';
    return false;
}

// QR in a white card on the bottom screen, Cancel pill below it.
static void draw_qr_bottom(const char *text)
{
    static uint8_t qrcode[qrcodegen_BUFFER_LEN_MAX];
    static uint8_t temp[qrcodegen_BUFFER_LEN_MAX];
    ui_bg(ui_bottom);
    ui_card(ui_bottom, 50, 4, 156, 156);
    ui_pill_small(ui_bottom, 68, 164, 120, 24, "Cancel", false);
    if (!qrcodegen_encodeText(text, temp, qrcode, qrcodegen_Ecc_MEDIUM,
                              qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                              qrcodegen_Mask_AUTO, true))
        return;

    int size = qrcodegen_getSize(qrcode);
    int scale = 144 / (size + 8);
    if (scale < 1)
        scale = 1;
    int drawn = (size + 8) * scale;
    int ox = (256 - drawn) / 2;
    int oy = 4 + (156 - drawn) / 2;
    for (int my = 0; my < size; my++)
        for (int mx = 0; mx < size; mx++)
            if (qrcodegen_getModule(qrcode, mx, my))
                ui_rect(ui_bottom, ox + (mx + 4) * scale,
                        oy + (my + 4) * scale, scale, scale, COL_INK);
}

static void pairing_draw_top(const char *ip_str, int code)
{
    ui_bg(ui_top);
    int y = ui_header(ui_top, "Set up DSimmich");
    y += ui_text_wrap(ui_top, &font12, 14, y, 228, COL_INK,
                      "Scan the QR code with your phone camera, then sign "
                      "in to Immich.");
    y += 10;
    ui_text(ui_top, &font12, 14, y, COL_MUTED, "Pairing code");
    y += 18;
    char spaced[32];
    snprintf(spaced, sizeof(spaced), "%d %d %d %d %d %d", code / 100000 % 10,
             code / 10000 % 10, code / 1000 % 10, code / 100 % 10,
             code / 10 % 10, code % 10);
    ui_text(ui_top, &font28b, 14, y, COL_BLUE_D, spaced);
    y += 46;
    char url[64];
    snprintf(url, sizeof(url), "http://%s/", ip_str);
    ui_text(ui_top, &font12b, 14, y, COL_INK, url);
    ui_text(ui_top, &font10, 14, 172, COL_MUTED,
            "Your password is never stored.");
}

// Runs the pairing server until paired or B is pressed.
static bool pairing_mode(void)
{
    struct in_addr ip = local_ip();
    char ip_str[32];
    snprintf(ip_str, sizeof(ip_str), "%s", inet_ntoa(ip));

    srand((unsigned)time(NULL) ^ (unsigned)ip.s_addr);
    int code = 100000 + (rand() % 900000);

    char url[96];
    snprintf(url, sizeof(url), "http://%s/?code=%06d", ip_str, code);

    pairing_draw_top(ip_str, code);

    draw_qr_bottom(url);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0)
    {
        ui_log_clear("Set up DSimmich");
        ui_log("Cannot open socket.");
        return false;
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(80);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(server_fd, 4) != 0)
    {
        close(server_fd);
        ui_log_clear("Set up DSimmich");
        ui_log("Cannot start setup server.");
        return false;
    }

    ioctl(server_fd, FIONBIO, (char *)&opt);

    bool paired = false;
    bool done = false;
    static char request[8192];

    while (!done)
    {
        wait_vblank();
        scanKeys();
        if (keysDown() & KEY_B)
            break;
        if (keysDown() & KEY_TOUCH)
        {
            touchPosition pos;
            touchRead(&pos);
            if (pos.py >= 164)
                break;
        }

        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client = accept(server_fd, (struct sockaddr *)&client_addr,
                            &client_len);
        if (client < 0)
            continue;

        // Read request headers plus body per Content-Length.
        size_t used = 0;
        request[0] = '\0';
        int idle = 0;
        while (used + 1 < sizeof(request) && idle < 60 * 5)
        {
            int n = recv(client, request + used, sizeof(request) - used - 1, 0);
            if (n > 0)
            {
                used += n;
                request[used] = '\0';
                idle = 0;
                char *hdr_end = strstr(request, "\r\n\r\n");
                if (hdr_end != NULL)
                {
                    char *cl = find_ci(request, "Content-Length:");
                    long want = (cl != NULL && cl < hdr_end)
                                    ? strtol(cl + 15, NULL, 10)
                                    : 0;
                    size_t body_have = used - (hdr_end + 4 - request);
                    if ((long)body_have >= want)
                        break;
                }
            }
            else if (n == 0)
            {
                break;
            }
            else
            {
                idle++;
                wait_vblank();
            }
        }

        if (strncmp(request, "GET /", 5) == 0)
        {
            char header[256];
            int header_len = snprintf(header, sizeof(header),
                "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"
                "Content-Length: %u\r\nConnection: close\r\n\r\n",
                (unsigned)strlen(setup_page));
            send_all(client, header, header_len);
            send_str(client, setup_page);
        }
        else if (strncmp(request, "POST /setup", 11) == 0)
        {
            char *body = strstr(request, "\r\n\r\n");
            body = body ? body + 4 : request;

            char f_code[16], f_server[192], f_email[128];
            char f_password[128], f_apikey[160];
            form_field(body, "code", f_code, sizeof(f_code));
            form_field(body, "server", f_server, sizeof(f_server));
            form_field(body, "email", f_email, sizeof(f_email));
            form_field(body, "password", f_password, sizeof(f_password));
            form_field(body, "apikey", f_apikey, sizeof(f_apikey));

            // Strip trailing slash from server address.
            size_t sn = strlen(f_server);
            while (sn > 0 && f_server[sn - 1] == '/')
                f_server[--sn] = '\0';

            const char *reply;
            if (atoi(f_code) != code)
            {
                reply = "Wrong pairing code. Check the DSi screen.";
            }
            else
            {
                ui_bottom_hint(NULL);
                ui_log_clear("Pairing");
                ui_log("Pairing...");

                bool ok;
                if (f_apikey[0] != '\0')
                    ok = immich_pair_with_key(f_server, f_apikey);
                else
                    ok = immich_pair_with_login(f_server, f_email, f_password);

                memset(f_password, 0, sizeof(f_password));

                if (ok)
                {
                    paired = true;
                    done = true;
                    reply = "Paired. You can close this page.";
                    ui_log("Paired with %s", cfg_server);
                }
                else
                {
                    reply = "Pairing failed. Check the DSi screen, "
                            "then try again.";
                    ui_log("Try again, or press B to cancel.");
                    draw_qr_bottom(url);
                }
            }

            char page[512];
            int page_len = snprintf(page, sizeof(page),
                "<!DOCTYPE html><html><head><meta name=\"viewport\" "
                "content=\"width=device-width,initial-scale=1\"></head>"
                "<body style=\"font-family:sans-serif;margin:2em\">"
                "<h1>DSimmich</h1><p>%s</p></body></html>", reply);
            char header[256];
            int header_len = snprintf(header, sizeof(header),
                "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"
                "Content-Length: %d\r\nConnection: close\r\n\r\n", page_len);
            send_all(client, header, header_len);
            send_all(client, page, page_len);
        }

        close(client);
    }

    close(server_fd);
    ui_bottom_hint(NULL);
    return paired;
}

// --------------------------------------------------------------------- sync

static bool photo_selected[MAX_PHOTOS];
static bool photo_is_new[MAX_PHOTOS];
static long photo_sizes[MAX_PHOTOS];

// Scans DCIM and marks which photos are new. Returns new count.
static int scan_photos(void)
{
    photo_count = 0;
    scan_dir(photo_root(), 0);
    int new_count = 0;
    for (int i = 0; i < photo_count; i++)
    {
        struct stat st;
        photo_sizes[i] = (stat(photo_paths[i], &st) == 0) ? (long)st.st_size : 0;
        photo_is_new[i] = !already_uploaded(photo_paths[i], photo_sizes[i]);
        photo_selected[i] = photo_is_new[i];
        if (photo_is_new[i])
            new_count++;
    }
    return new_count;
}

static int selected_count(void)
{
    int n = 0;
    for (int i = 0; i < photo_count; i++)
        if (photo_selected[i])
            n++;
    return n;
}

// Returns true on a fresh touch tap, with pixel coordinates.
static bool touch_tap(int *x, int *y)
{
    if (!(keysDown() & KEY_TOUCH))
        return false;
    touchPosition pos;
    touchRead(&pos);
    *x = pos.px;
    *y = pos.py;
    return true;
}

// Pill buttons on the bottom screen (256x192). Geometry is per screen.
typedef struct {
    int x, y, w, h;
    const char *label;
} Btn;

static void draw_btns(const Btn *btns, int count, int highlight)
{
    ui_bg(ui_bottom);
    for (int i = 0; i < count; i++)
        ui_pill(ui_bottom, btns[i].x, btns[i].y, btns[i].w, btns[i].h,
                btns[i].label, i == highlight);
}

// Waits for a choice. Returns button index, or -1 B, -2 START, -4 L, -5 R.
// D-pad moves the highlight in a grid of cols columns, A activates it.
static int wait_choice(const Btn *btns, int count, int cols, int *highlight)
{
    while (1)
    {
        wait_vblank();
        scanKeys();
        u16 keys = keysDown();

        if (keys & KEY_B)
            return -1;
        if (keys & KEY_START)
            return -2;
        if (keys & KEY_L)
            return -4;
        if (keys & KEY_R)
            return -5;
        int move = 0;
        if (keys & KEY_LEFT)
            move = -1;
        else if (keys & KEY_RIGHT)
            move = 1;
        else if (keys & KEY_UP)
            move = -cols;
        else if (keys & KEY_DOWN)
            move = cols;
        if (move != 0)
        {
            int old = *highlight;
            int next = old + move;
            if (next < 0)
                next += count;
            if (next >= count)
                next -= count;
            *highlight = next;
            ui_pill(ui_bottom, btns[old].x, btns[old].y, btns[old].w,
                    btns[old].h, btns[old].label, false);
            ui_pill(ui_bottom, btns[next].x, btns[next].y, btns[next].w,
                    btns[next].h, btns[next].label, true);
        }
        if (keys & KEY_A)
            return *highlight;

        int tx, ty;
        if (touch_tap(&tx, &ty))
            for (int i = 0; i < count; i++)
                if (tx >= btns[i].x && tx < btns[i].x + btns[i].w &&
                    ty >= btns[i].y && ty < btns[i].y + btns[i].h)
                {
                    *highlight = i;
                    return i;
                }
    }
}

// Waits for A, B, START, or a tap.
static void wait_press(void)
{
    while (1)
    {
        wait_vblank();
        scanKeys();
        int tx, ty;
        if ((keysDown() & (KEY_A | KEY_B | KEY_START)) || touch_tap(&tx, &ty))
            return;
    }
}

// Simple message screen: card on top, Continue pill below.
static void msg_screen(const char *title, const char *body)
{
    ui_bg(ui_top);
    int y = ui_header(ui_top, title);
    ui_card(ui_top, 10, y, 236, 192 - y - 10);
    ui_text_wrap(ui_top, &font12, 20, y + 10, 216, COL_INK, body);
    ui_bg(ui_bottom);
    ui_pill(ui_bottom, 58, 70, 140, 52, "Continue", true);
    wait_press();
}

static bool confirm_upload(int count)
{
    char title[48], body[256];
    snprintf(title, sizeof(title), "Upload %d photo%s?", count,
             count == 1 ? "" : "s");
    snprintf(body, sizeof(body), "Server: %s\n\nSource: %s", cfg_server,
             source_nand ? "System memory" : "SD card");
    ui_bg(ui_top);
    int y = ui_header(ui_top, title);
    ui_card(ui_top, 10, y, 236, 192 - y - 10);
    ui_text_wrap(ui_top, &font12, 20, y + 10, 216, COL_INK, body);

    const Btn btns[] = {
        {28, 36, 200, 52, "Upload"},
        {28, 104, 200, 52, "Cancel"},
    };
    int highlight = 0;
    draw_btns(btns, 2, highlight);
    while (1)
    {
        int choice = wait_choice(btns, 2, 1, &highlight);
        if (choice <= -3)
            continue;
        return choice == 0;
    }
}

static void sync_draw(int done, int total, const char *current,
                      int uploaded, int failed)
{
    ui_bg(ui_top);
    int y = ui_header(ui_top, "Uploading");
    y += ui_text_wrap(ui_top, &font12, 14, y, 228, COL_MUTED, cfg_server);
    y += 12;
    ui_progress(ui_top, 14, y, 228, 18,
                total > 0 ? done * 1000 / total : 0);
    y += 28;
    char line[96];
    snprintf(line, sizeof(line), "%d of %d", done, total);
    ui_text(ui_top, &font15b, 14, y, COL_INK, line);
    snprintf(line, sizeof(line), "%d done, %d failed", uploaded, failed);
    ui_text(ui_top, &font12, 14 + 90, y + 3, COL_MUTED, line);
    y += 30;
    if (current)
        ui_text_wrap(ui_top, &font12, 14, y, 228, COL_INK, current);

    ui_bg(ui_bottom);
    ui_pill(ui_bottom, 28, 70, 200, 52, "Cancel upload", false);
    ui_text_center(ui_bottom, &font10, 128, 134, COL_MUTED,
                   "Stops between photos");
}

static void sync_selected(void)
{
    Server srv;
    if (!parse_server(cfg_server, &srv))
    {
        char body[256];
        snprintf(body, sizeof(body),
                 "Saved server address is bad:\n%s\n\nUse Setup to pair "
                 "again.", cfg_server);
        msg_screen("Upload", body);
        return;
    }

    int total = selected_count();
    if (total == 0)
        return;
    if (!confirm_upload(total))
        return;

    int done = 0, uploaded = 0, failed = 0;
    bool cancelled = false;
    static char failed_names[16][64];
    static int failed_status[16];
    mkdir(CONFIG_DIR, 0777);
    FILE *log = fopen(CONFIG_DIR "/last-sync.txt", "w");
    sync_draw(0, total, NULL, 0, 0);
    for (int i = 0; i < photo_count && !cancelled; i++)
    {
        if (!photo_selected[i])
            continue;

        const char *name = strrchr(photo_paths[i], '/');
        name = name ? name + 1 : photo_paths[i];
        sync_draw(done, total, name, uploaded, failed);

        int status = immich_upload(&srv, photo_paths[i]);
        if (status == 200 || status == 201)
        {
            mark_uploaded(photo_paths[i], photo_sizes[i]);
            photo_is_new[i] = false;
            uploaded++;
            if (log != NULL)
                fprintf(log, "%s HTTP %d\n", name, status);
        }
        else
        {
            if (failed < 16)
            {
                snprintf(failed_names[failed], sizeof(failed_names[0]),
                         "%s", name);
                failed_status[failed] = status;
            }
            if (log != NULL)
                fprintf(log, "%s FAILED %d %s %s\n", name, status,
                        upload_error_text(status), last_upload_error);
            failed++;
        }
        done++;
        sync_draw(done, total, name, uploaded, failed);

        // Cancel between photos: B or tap the bottom button.
        scanKeys();
        int tx, ty;
        if ((keysDown() & KEY_B) || touch_tap(&tx, &ty))
            cancelled = true;
        wait_vblank();
    }

    if (log != NULL)
    {
        fprintf(log, "Uploaded: %d Failed: %d\n", uploaded, failed);
        fclose(log);
    }

    ui_bg(ui_top);
    int y = ui_header(ui_top, cancelled ? "Cancelled" : "Finished");
    ui_card(ui_top, 10, y, 236, 192 - y - 10);
    int cy = y + 10;
    char line[128];
    snprintf(line, sizeof(line), "Uploaded: %d    Failed: %d", uploaded,
             failed);
    ui_text(ui_top, &font15b, 20, cy, COL_INK, line);
    cy += 28;
    for (int i = 0; i < failed && i < 5; i++)
    {
        snprintf(line, sizeof(line), "%s: %d %s", failed_names[i],
                 failed_status[i], upload_error_text(failed_status[i]));
        ui_text(ui_top, &font12, 20, cy, COL_RED, line);
        cy += 19;
    }
    if (failed > 5)
    {
        snprintf(line, sizeof(line), "...and %d more, see log", failed - 5);
        ui_text(ui_top, &font12, 20, cy, COL_MUTED, line);
        cy += 19;
    }
    if (failed > 0)
    {
        ui_text(ui_top, &font10, 20, cy, COL_MUTED,
                "Log: dsimmich/last-sync.txt");
        cy += 16;
    }
    if (done < total)
    {
        snprintf(line, sizeof(line), "Not attempted: %d", total - done);
        ui_text(ui_top, &font12, 20, cy, COL_MUTED, line);
    }
    ui_bg(ui_bottom);
    ui_pill(ui_bottom, 58, 70, 140, 52, "Continue", true);
    wait_press();
}

// ------------------------------------------------------------------ preview

// JPEG preview via TJpgDec (vendored, ChaN), decoded into a 160x120 RAM
// cache and blitted into the top framebuffer. DSi photos are 640x480.
static FILE *preview_file;
static uint16_t preview_cache[160 * 120];
static int preview_w, preview_h;
static int preview_shown_index = -1;

static size_t preview_input(JDEC *jd, uint8_t *buff, size_t nbyte)
{
    (void)jd;
    if (buff != NULL)
        return fread(buff, 1, nbyte, preview_file);
    return fseek(preview_file, (long)nbyte, SEEK_CUR) == 0 ? nbyte : 0;
}

static int preview_output(JDEC *jd, void *bitmap, JRECT *rect)
{
    (void)jd;
    const uint16_t *src = (const uint16_t *)bitmap;
    for (int y = rect->top; y <= rect->bottom; y++)
        for (int x = rect->left; x <= rect->right; x++)
        {
            uint16_t px = *src++;
            if (x < 0 || x >= 160 || y < 0 || y >= 120)
                continue;
            // RGB565 to DS BGR555 with alpha bit
            uint16_t r = (px >> 11) & 31;
            uint16_t g = (px >> 6) & 31;
            uint16_t b = px & 31;
            preview_cache[y * 160 + x] = 0x8000 | (b << 10) | (g << 5) | r;
        }
    return 1;
}

// Decodes photo index into the cache. No-op if already decoded.
static void preview_decode(int index)
{
    if (index == preview_shown_index)
        return;
    preview_shown_index = index;
    preview_w = preview_h = 0;
    for (int i = 0; i < 160 * 120; i++)
        preview_cache[i] = 0x8000; // black

    preview_file = fopen(photo_paths[index], "rb");
    if (preview_file == NULL)
        return;
    static uint8_t work[4096];
    JDEC jd;
    if (jd_prepare(&jd, preview_input, work, sizeof(work), NULL) == JDR_OK)
    {
        int scale = 0;
        while (((jd.width >> scale) > 160 || (jd.height >> scale) > 120) &&
               scale < 3)
            scale++;
        preview_w = jd.width >> scale;
        preview_h = jd.height >> scale;
        jd_decomp(&jd, preview_output, scale);
    }
    fclose(preview_file);
    preview_file = NULL;
}

static const char *photo_name(int i)
{
    const char *name = strrchr(photo_paths[i], '/');
    return name ? name + 1 : photo_paths[i];
}

static void picker_draw_top(int highlight, int new_count, bool preview_on)
{
    ui_bg(ui_top);
    if (preview_on && photo_count > 0)
    {
        preview_decode(highlight);
        int ox = (256 - 160) / 2, oy = 6;
        ui_fill_round(ui_top, ox - 3, oy - 3, 166, 126, 6, COL_CARD);
        ui_border_round(ui_top, ox - 3, oy - 3, 166, 126, 6, COL_BORDER);
        int ix = ox + (160 - preview_w) / 2;
        int iy = oy + (120 - preview_h) / 2;
        for (int y = 0; y < preview_h; y++)
            for (int x = 0; x < preview_w; x++)
                ui_top[(iy + y) * 256 + ix + x] = preview_cache[y * 160 + x];
        char line[96];
        ui_text(ui_top, &font15b, 14, 138, COL_INK, photo_name(highlight));
        snprintf(line, sizeof(line), "%ld KB, %s",
                 photo_sizes[highlight] / 1024,
                 photo_is_new[highlight] ? "new" : "already uploaded");
        ui_text(ui_top, &font12, 14, 162,
                photo_is_new[highlight] ? COL_GREEN : COL_MUTED, line);
        snprintf(line, sizeof(line), "%d photos, %d new, %d selected",
                 photo_count, new_count, selected_count());
        ui_text(ui_top, &font10, 14, 176, COL_MUTED, line);
        return;
    }

    int y = ui_header(ui_top, "Choose photos");
    ui_card(ui_top, 10, y, 236, 96);
    char line[96];
    int cy = y + 10;
    ui_circle(ui_top, 26, cy + 8, 6, UI_RGB(15, 20, 27));
    snprintf(line, sizeof(line), "%d photos on %s", photo_count,
             source_nand ? "system memory" : "SD card");
    ui_text(ui_top, &font12, 42, cy, COL_INK, line);
    cy += 24;
    ui_circle(ui_top, 26, cy + 8, 6, COL_BLUE);
    snprintf(line, sizeof(line), "%d new", new_count);
    ui_text(ui_top, &font12, 42, cy, COL_INK, line);
    cy += 24;
    ui_circle(ui_top, 26, cy + 8, 6, COL_GREEN);
    snprintf(line, sizeof(line), "%d selected", selected_count());
    ui_text(ui_top, &font12, 42, cy, COL_INK, line);
    cy += 32;
    if (photo_count > 0)
    {
        ui_text(ui_top, &font15b, 14, cy, COL_INK, photo_name(highlight));
        snprintf(line, sizeof(line), "%ld KB, %s",
                 photo_sizes[highlight] / 1024,
                 photo_is_new[highlight] ? "new" : "already uploaded");
        ui_text(ui_top, &font12, 14, cy + 24,
                photo_is_new[highlight] ? COL_GREEN : COL_MUTED, line);
    }
    else
    {
        snprintf(line, sizeof(line), "No photos in %s", photo_root());
        ui_text_wrap(ui_top, &font12, 14, cy, 228, COL_INK, line);
    }
    ui_text(ui_top, &font10, 14, 176, COL_MUTED,
            "SELECT: preview    START: upload    B: back");
}

static void picker_draw_bottom(int highlight, int window_start, int window_size)
{
    ui_bg(ui_bottom);
    for (int row = 0; row < window_size; row++)
    {
        int i = window_start + row;
        if (i >= photo_count)
            break;
        int y = 4 + row * 30;
        if (i == highlight)
        {
            ui_fill_round(ui_bottom, 6, y, 244, 28, 14, COL_ROW_HL);
            ui_border_round(ui_bottom, 6, y, 244, 28, 14, COL_BLUE);
        }
        int cx = 24, cy = y + 14;
        if (photo_selected[i])
        {
            ui_circle(ui_bottom, cx, cy, 9, COL_GREEN);
            // White check mark, two strokes.
            for (int t = 0; t < 4; t++)
            {
                ui_rect(ui_bottom, cx - 5 + t, cy + t - 1, 2, 2, COL_CARD);
                ui_rect(ui_bottom, cx - 1 + t, cy + 2 - t, 2, 2, COL_CARD);
            }
        }
        else
        {
            ui_circle(ui_bottom, cx, cy, 9, COL_CARD);
            ui_ring(ui_bottom, cx, cy, 9, COL_BORDER);
        }
        ui_text(ui_bottom, &font12b, 42, y + 6, COL_INK, photo_name(i));
        const char *tag = photo_is_new[i] ? "new" : "uploaded";
        ui_text(ui_bottom, &font10,
                244 - ui_text_width(&font10, tag), y + 8,
                photo_is_new[i] ? COL_GREEN : COL_MUTED, tag);
    }
    ui_pill_small(ui_bottom, 6, 162, 58, 24, "Upload", true);
    ui_pill_small(ui_bottom, 68, 162, 58, 24, "All new", false);
    ui_pill_small(ui_bottom, 130, 162, 52, 24, "None", false);
    ui_pill_small(ui_bottom, 186, 162, 64, 24, "Back", false);
}

// Photo picker: tap rows to toggle, D-pad + A also works.
static void photo_picker(void)
{
    int new_count = scan_photos();
    int highlight = 0;
    int window_start = 0;
    bool preview_on = false;
    const int window_size = 5;

    bool dirty = true;
    while (1)
    {
        if (highlight < window_start)
            window_start = highlight;
        if (highlight >= window_start + window_size)
            window_start = highlight - window_size + 1;

        if (dirty)
        {
            picker_draw_top(highlight, new_count, preview_on);
            picker_draw_bottom(highlight, window_start, window_size);
            dirty = false;
        }

        wait_vblank();
        scanKeys();
        u16 keys = keysDown();
        if (keys)
            dirty = true;

        if (keys & (KEY_SELECT | KEY_X))
            preview_on = !preview_on;
        if (keys & KEY_B)
            return;
        if (keys & KEY_UP && highlight > 0)
            highlight--;
        if (keys & KEY_DOWN && highlight + 1 < photo_count)
            highlight++;
        if (keys & (KEY_L | KEY_LEFT))
            highlight = highlight > window_size ? highlight - window_size : 0;
        if (keys & (KEY_R | KEY_RIGHT))
        {
            highlight += window_size;
            if (highlight >= photo_count)
                highlight = photo_count > 0 ? photo_count - 1 : 0;
        }
        if ((keys & KEY_A) && photo_count > 0)
            photo_selected[highlight] = !photo_selected[highlight];
        if (keys & KEY_START)
        {
            sync_selected();
            new_count = 0;
            for (int i = 0; i < photo_count; i++)
                if (photo_is_new[i])
                    new_count++;
        }

        int tx, ty;
        if (touch_tap(&tx, &ty))
        {
            dirty = true;
            if (ty >= 4 && ty < 4 + window_size * 30)
            {
                int i = window_start + (ty - 4) / 30;
                if (i < photo_count)
                {
                    highlight = i;
                    if (tx < 40)
                        photo_selected[i] = !photo_selected[i];
                }
            }
            else if (ty >= 162)
            {
                if (tx < 64)
                {
                    sync_selected();
                    new_count = 0;
                    for (int i = 0; i < photo_count; i++)
                        if (photo_is_new[i])
                            new_count++;
                }
                else if (tx < 126)
                {
                    for (int i = 0; i < photo_count; i++)
                        photo_selected[i] = photo_is_new[i];
                }
                else if (tx < 182)
                {
                    for (int i = 0; i < photo_count; i++)
                        photo_selected[i] = false;
                }
                else
                {
                    return;
                }
            }
        }
    }
}

static void test_connection(void)
{
    ui_log_clear("Test connection");
    ui_bottom_hint(NULL);
    ui_log("Testing %s ...", cfg_server);

    Server srv;
    if (!parse_server(cfg_server, &srv))
    {
        ui_log("Bad server address.");
        msg_screen("Test connection", "Bad server address.");
        return;
    }

    int sfd = connect_server(&srv);
    if (sfd < 0)
    {
        msg_screen("Test connection",
                   "Cannot reach the server. Check the address and that "
                   "Immich is running.");
        return;
    }

    char request[512];
    int n = snprintf(request, sizeof(request),
        "GET %s/api/server/ping HTTP/1.1\r\n"
        "Host: %s:%d\r\nConnection: close\r\n\r\n",
        srv.base, srv.host, srv.port);
    static char resp[2048];
    int status = -1;
    if (send_all(sfd, request, n))
        status = read_response(sfd, resp, sizeof(resp));
    close(sfd);

    char body[128];
    if (status == 200)
        snprintf(body, sizeof(body), "Server is up. Immich answered.");
    else
        snprintf(body, sizeof(body), "Server answered HTTP %d.", status);
    msg_screen("Test connection", body);
}

static void unpair(void)
{
    char body[320];
    snprintf(body, sizeof(body),
             "%s\n\nUpload history is kept. The API key stays valid in "
             "Immich until revoked there.", cfg_server);
    ui_bg(ui_top);
    int y = ui_header(ui_top, "Forget this server?");
    ui_card(ui_top, 10, y, 236, 192 - y - 10);
    ui_text_wrap(ui_top, &font12, 20, y + 10, 216, COL_INK, body);

    const Btn btns[] = {
        {28, 36, 200, 52, "Yes, unpair"},
        {28, 104, 200, 52, "Cancel"},
    };
    int highlight = 1; // default to Cancel, destructive action
    draw_btns(btns, 2, highlight);
    while (1)
    {
        int choice = wait_choice(btns, 2, 1, &highlight);
        if (choice <= -3)
            continue;
        if (choice == 0)
        {
            remove(CONFIG_PATH);
            cfg_server[0] = '\0';
            cfg_api_key[0] = '\0';
        }
        return;
    }
}

// Opens the official Nintendo DSi Camera app via the launcher warmboot
// autoload request (TLNC at 0x02000300, GBATEK "DSi Autoload on Warmboot").
// Unlaunch and the stock launcher both honor it on reset. Camera title ID
// is 00030005-484E49xx, xx = region; look the region up in the title list
// the launcher leaves at 0x02FFD800, default to US (HNIE).
static void open_system_title(u32 high, u32 prefix, const char *label)
{
    ui_log_clear(label);
    ui_bottom_hint(NULL);
    ui_log("Opening %s...", label);

    u32 low = prefix | 0x45; // default region: E (North America)
    const u8 *titles = (const u8 *)0x02FFD800;
    int count = titles[0];
    if (count > 0x76)
        count = 0;
    for (int i = 0; i < count; i++)
    {
        const u32 *id = (const u32 *)(titles + 0x50 + i * 8);
        if (id[1] == high && (id[0] & 0xFFFFFF00) == prefix)
        {
            low = id[0];
            break;
        }
    }

    volatile u32 *req = (volatile u32 *)0x02000300;
    for (int i = 0; i < 8; i++)
        req[i] = 0;
    req[0] = 0x434E4C54; // "TLNC"
    req[1] = 0x1801;     // version 1, CRC length 0x18
    req[2] = low;        // old title
    req[3] = high;
    req[4] = low;        // new title
    req[5] = high;
    req[6] = 0x17;       // valid, DSiWare boottype
    u16 crc = 0xFFFF;
    const u8 *data = (const u8 *)(req + 2);
    for (int i = 0; i < 24; i++)
    {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xA001 : 0);
    }
    req[1] |= (u32)crc << 16;

    // Clear any stale Unlaunch path-autoload so TLNC decides.
    memset((void *)0x02000800, 0, 0x400);
    DC_FlushRange((void *)0x02000300, 0x100);
    DC_FlushRange((void *)0x02000800, 0x400);

    systemReboot(); // DSi only; sets the warmboot flag and resets
    while (1)
        wait_vblank();
}

static void open_dsi_camera(void)
{
    open_system_title(0x00030005, 0x484E4900, "DSi Camera"); // HNIx
}

static void open_wifi_settings(void)
{
    // System Settings; Wi-Fi setup lives under Internet there.
    open_system_title(0x00030015, 0x484E4200, "System Settings"); // HNBx
}

static bool confirm_exit(void)
{
    ui_bg(ui_top);
    ui_header(ui_top, "Exit DSimmich?");
    ui_card(ui_top, 10, 52, 236, 80);
    ui_text_wrap(ui_top, &font12, 20, 66, 216, COL_INK,
                 "Your pairing and upload history stay saved.");
    const Btn btns[] = {
        {28, 36, 200, 52, "Exit"},
        {28, 104, 200, 52, "Cancel"},
    };
    int highlight = 1; // Cancel by default
    draw_btns(btns, 2, highlight);
    while (1)
    {
        int choice = wait_choice(btns, 2, 1, &highlight);
        if (choice == 0)
            return true;
        if (choice == 1 || choice == -1)
            return false;
    }
}

// --------------------------------------------------------------------- main

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    ui_init();
    ui_log_clear("DSimmich");
    ui_bottom_hint(NULL);
    ui_log("DSi photos to Immich");

    if (!isDSiMode())
        ui_log("Warning: DS mode. WPA2 and SD need DSi mode.");

    if (!fatInitDefault())
    {
        ui_log("Cannot read the SD card. Launch from the SD card in DSi "
               "mode.");
        goto exit_loop;
    }
    if (isDSiMode())
        nand_ok = nandInit(true); // read-only system memory photos

    ui_log("Initializing Wi-Fi...");
    if (!Wifi_InitDefault(INIT_ONLY | WIFI_ATTEMPT_DSI_MODE))
    {
        ui_log("Cannot initialize Wi-Fi.");
        goto exit_loop;
    }

    while (!wifi_connect())
    {
        ui_bg(ui_top);
        ui_header(ui_top, "Wi-Fi");
        ui_card(ui_top, 10, 52, 236, 96);
        ui_text_wrap(ui_top, &font12, 20, 66, 216, COL_INK,
                     "Could not connect to a saved network. Check the "
                     "network is in range, or set it up in System "
                     "Settings under Internet. Slots 4-6 support WPA2.");
        const Btn btns[] = {
            {8, 8, 116, 52, "Retry"},
            {132, 8, 116, 52, "Wi-Fi settings"},
            {8, 68, 240, 52, "Exit"},
        };
        int highlight = 0;
        draw_btns(btns, 3, highlight);
        int choice;
        do
        {
            choice = wait_choice(btns, 3, 2, &highlight);
        } while (choice <= -3);
        if (choice == 1)
            open_wifi_settings();
        if (choice != 0)
            goto exit_loop;
        ui_log_clear("DSimmich");
        ui_bottom_hint(NULL);
    }

    load_config();

    {
        int page = 0;
        int highlight = 0;

        while (1)
        {
            bool have_config = cfg_server[0] != '\0';
            int new_count = have_config ? scan_photos() : 0;

            // Top: status card.
            ui_bg(ui_top);
            int y = ui_header(ui_top, "DSimmich");
            if (have_config)
            {
                ui_text(ui_top, &font12, 14, y, COL_MUTED, "Connected to");
                y += 18;
                y += ui_text_wrap(ui_top, &font15b, 14, y, 228, COL_INK,
                                  cfg_server);
                y += 10;
                char line[80];
                ui_circle(ui_top, 22, y + 8, 6, UI_RGB(15, 20, 27));
                snprintf(line, sizeof(line), "%d photos on %s", photo_count,
                         source_nand ? "system memory" : "SD card");
                ui_text(ui_top, &font12, 38, y, COL_INK, line);
                y += 24;
                ui_circle(ui_top, 22, y + 8, 6, COL_BLUE);
                snprintf(line, sizeof(line), "%d new", new_count);
                ui_text(ui_top, &font12, 38, y, COL_INK, line);
                y += 24;
                ui_circle(ui_top, 22, y + 8, 6, UI_RGB(15, 20, 27));
                snprintf(line, sizeof(line), "%d already uploaded",
                         photo_count - new_count);
                ui_text(ui_top, &font12, 38, y, COL_INK, line);
            }
            else
            {
                ui_card(ui_top, 10, y, 236, 96);
                ui_text_wrap(ui_top, &font12, 20, y + 10, 216, COL_INK,
                             "Not set up yet. Tap Setup / pairing to "
                             "connect your Immich server.");
            }
            char footer[48];
            snprintf(footer, sizeof(footer), "Menu %d/2    L/R: swap menu",
                     page + 1);
            ui_text(ui_top, &font10, 14, 176, COL_MUTED, footer);

            // Bottom: pill grid. Page 1 is 2x3 like the mockup; page 2
            // uses wide pills since labels are longer.
            char source_label[40];
            snprintf(source_label, sizeof(source_label), "Source: %s",
                     source_nand ? "System memory" : "SD card");
            const Btn btns1[] = {
                {8, 8, 116, 52, "Sync new photos"},
                {132, 8, 116, 52, "Choose photos"},
                {8, 68, 116, 52, "Test connection"},
                {132, 68, 116, 52, "Setup / pairing"},
                {8, 128, 116, 52, "Unpair"},
                {132, 128, 116, 52, "Exit"},
            };
            const Btn btns2[] = {
                {8, 8, 116, 52, "Open DSi Camera"},
                {132, 8, 116, 52, source_label},
                {8, 68, 116, 52, "Wi-Fi settings"},
                {132, 68, 116, 52, "Exit"},
            };
            const Btn *btns = page == 0 ? btns1 : btns2;
            int count = page == 0 ? 6 : 4;
            int cols = 2;
            if (highlight >= count)
                highlight = 0;
            draw_btns(btns, count, highlight);

            int choice = wait_choice(btns, count, cols, &highlight);
            if (choice == -4 || choice == -5)
            {
                page ^= 1;
                highlight = 0;
                continue;
            }
            if (choice == -2)
            {
                if (confirm_exit())
                    break;
                continue;
            }
            if (choice < 0)
                continue;
            if (page == 1)
            {
                if (choice == 0)
                    open_dsi_camera();
                if (choice == 2)
                    open_wifi_settings();
                if (choice == 3)
                {
                    if (confirm_exit())
                        break; // Exit
                    continue;
                }
                // Toggle photo source, saved in config.
                if (!source_nand && !nand_ok)
                {
                    msg_screen("Photo source",
                               "System memory unavailable. NAND mount "
                               "failed.");
                }
                else
                {
                    source_nand = !source_nand;
                    save_config();
                }
                continue;
            }
            if (choice == 5)
            {
                if (confirm_exit())
                    break;
                continue;
            }

            if (choice == 3)
            {
                pairing_mode();
                continue;
            }
            if (!have_config)
            {
                msg_screen("Set up first",
                           "Tap Setup / pairing to connect your Immich "
                           "server.");
                continue;
            }

            switch (choice)
            {
                case 0: // Sync new: preselect new, confirm, upload
                    scan_photos();
                    if (selected_count() == 0)
                    {
                        char body[128];
                        snprintf(body, sizeof(body),
                                 "Nothing new to upload. All %d photos "
                                 "are already in Immich.", photo_count);
                        msg_screen("Sync new photos", body);
                    }
                    else
                    {
                        sync_selected();
                    }
                    break;
                case 1:
                    photo_picker();
                    break;
                case 2:
                    test_connection();
                    break;
                case 4:
                    unpair();
                    break;
            }
        }
    }

exit_loop:
    ui_bottom_hint("START: exit");
    while (1)
    {
        wait_vblank();
        scanKeys();
        if (keysDown() & KEY_START)
            break;
    }
    return 0;
}
