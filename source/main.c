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
#include "tjpgd.h"

#define CONFIG_DIR "sd:/dsimmich"
#define CONFIG_PATH CONFIG_DIR "/config.txt"
#define UPLOADED_PATH CONFIG_DIR "/uploaded.txt"
#define PHOTO_ROOT "sd:/DCIM"
#define MAX_PHOTOS 512
#define PATH_LEN 256

static PrintConsole topScreen;
static PrintConsole bottomScreen;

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
    fprintf(f, "server=%s\napi_key=%s\n", cfg_server, cfg_api_key);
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
    if (strncmp(url, "http://", 7) != 0)
        return false;
    const char *p = url + 7;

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
        printf("Bad server address.\nUse http://host:2283 form.\n");
        return false;
    }

    char esc_email[256], esc_pass[256];
    json_escape(email, esc_email, sizeof(esc_email));
    json_escape(password, esc_pass, sizeof(esc_pass));

    char json[640];
    snprintf(json, sizeof(json),
             "{\"email\":\"%s\",\"password\":\"%s\"}", esc_email, esc_pass);

    static char resp[8192];
    printf("Logging in...\n");
    int status = http_post_json(&srv, "/api/auth/login", json, NULL, NULL,
                                resp, sizeof(resp));
    memset(json, 0, sizeof(json));
    memset(esc_pass, 0, sizeof(esc_pass));

    char token[512];
    if (status < 200 || status >= 300 ||
        !json_string(resp, "accessToken", token, sizeof(token)))
    {
        printf("Login failed (HTTP %d).\n", status);
        return false;
    }

    printf("Creating API key...\n");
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
        printf("API key creation failed\n(HTTP %d).\n", status);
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
        printf("Bad server address.\nUse http://host:2283 form.\n");
        return false;
    }
    snprintf(cfg_server, sizeof(cfg_server), "%s", server_url);
    snprintf(cfg_api_key, sizeof(cfg_api_key), "%s", api_key);
    return save_config();
}

// Uploads one photo. Returns HTTP status or -1.
static int immich_upload(const Server *srv, const char *path)
{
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
        return -1;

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

    int status = -1;
    FILE *f = fopen(path, "rb");
    if (f != NULL && send_all(sfd, header, header_len) &&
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
        }
    }
    if (f != NULL)
        fclose(f);
    close(sfd);
    return status;
}

// ------------------------------------------------------------------- Wi-Fi

static bool wifi_connect(void)
{
    printf("Connecting to Wi-Fi...\n");
    printf("(saved console settings)\n\n");

    Wifi_EnableWifi();
    Wifi_AutoConnect();

    int old_status = -1;
    int frames = 0;
    while (frames < 60 * 45)
    {
        wait_vblank();
        frames++;

        scanKeys();
        if (keysDown() & KEY_B)
        {
            printf("Cancelled.\n");
            return false;
        }

        int status = Wifi_AssocStatus();
        if (status != old_status)
        {
            if (status >= 0 && status <= ASSOCSTATUS_CANNOTCONNECT)
                printf("%s\n", ASSOCSTATUS_STRINGS[status]);
            old_status = status;
        }
        if (status == ASSOCSTATUS_ASSOCIATED)
        {
            struct in_addr ip = Wifi_GetIPInfo(NULL, NULL, NULL, NULL);
            printf("Connected. IP: %s\n\n", inet_ntoa(ip));
            return true;
        }
        if (status == ASSOCSTATUS_CANNOTCONNECT)
        {
            printf("\nCannot connect.\n");
            printf("Check the Wi-Fi settings\nin System Settings.\n");
            printf("DSi slots 4-6 support WPA2.\n");
            return false;
        }
    }
    printf("Wi-Fi timed out.\n");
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

static void draw_qr_bottom(const char *text)
{
    static uint8_t qrcode[qrcodegen_BUFFER_LEN_MAX];
    static uint8_t temp[qrcodegen_BUFFER_LEN_MAX];
    if (!qrcodegen_encodeText(text, temp, qrcode, qrcodegen_Ecc_MEDIUM,
                              qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                              qrcodegen_Mask_AUTO, true))
        return;

    int size = qrcodegen_getSize(qrcode);
    int scale = 150 / (size + 8);
    if (scale < 1)
        scale = 1;
    int drawn = (size + 8) * scale;
    int ox = (256 - drawn) / 2;
    int oy = (160 - drawn) / 2;

    videoSetModeSub(MODE_5_2D);
    vramSetBankC(VRAM_C_SUB_BG);
    int bg = bgInitSub(3, BgType_Bmp8, BgSize_B8_256x256, 0, 0);
    BG_PALETTE_SUB[0] = RGB15(31, 31, 31);
    BG_PALETTE_SUB[1] = RGB15(0, 0, 0);
    uint16_t *gfx = bgGetGfxPtr(bg);

    // Bmp8 pixels are packed two per u16, low byte first.
    for (int y = 0; y < 192; y++)
    {
        for (int x = 0; x < 256; x += 2)
        {
            int px[2];
            for (int k = 0; k < 2; k++)
            {
                int mx = (x + k - ox) / scale - 4;
                int my = (y - oy) / scale - 4;
                bool dark = false;
                if (x + k >= ox && y >= oy && mx >= 0 && my >= 0 &&
                    mx < size && my < size)
                    dark = qrcodegen_getModule(qrcode, mx, my);
                px[k] = dark ? 1 : 0;
            }
            gfx[(y * 256 + x) / 2] = px[0] | (px[1] << 8);
        }
    }

    // Cancel bar along the bottom: tap it to leave pairing.
    for (int y = 164; y < 192; y++)
        for (int x = 0; x < 256; x += 2)
        {
            bool border = (y == 164 || y == 191 || x == 0 || x == 254);
            int px = border ? 0 : 1;
            gfx[(y * 256 + x) / 2] = px | (px << 8);
        }
}

static void restore_bottom_console(void)
{
    videoSetModeSub(MODE_0_2D);
    vramSetBankC(VRAM_C_SUB_BG);
    consoleInit(&bottomScreen, 0, BgType_Text4bpp, BgSize_T_256x256, 31, 3,
                false, true);
}

// Runs the pairing server until paired or B is pressed.
static bool pairing_mode(void)
{
    struct in_addr ip = Wifi_GetIPInfo(NULL, NULL, NULL, NULL);
    char ip_str[32];
    snprintf(ip_str, sizeof(ip_str), "%s", inet_ntoa(ip));

    srand((unsigned)time(NULL) ^ (unsigned)ip.s_addr);
    int code = 100000 + (rand() % 900000);

    char url[96];
    snprintf(url, sizeof(url), "http://%s/?code=%06d", ip_str, code);

    consoleSelect(&topScreen);
    consoleClear();
    printf("DSimmich setup\n\n");
    printf("On your phone, open:\n\n  http://%s/\n\n", ip_str);
    printf("Pairing code: %06d\n\n", code);
    printf("Or scan the QR code.\n\n");
    printf("Press B, or tap the black\nbar below the QR, to cancel.\n");

    draw_qr_bottom(url);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0)
    {
        restore_bottom_console();
        printf("Cannot open socket.\n");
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
        restore_bottom_console();
        printf("Cannot start setup server.\n");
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
                restore_bottom_console();
                consoleSelect(&topScreen);
                consoleClear();
                printf("Pairing...\n\n");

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
                    printf("\nPaired with %s\n", cfg_server);
                }
                else
                {
                    reply = "Pairing failed. Check the DSi screen, "
                            "then try again.";
                    draw_qr_bottom(url);
                    consoleSelect(&topScreen);
                    printf("\nTry again, or press B.\n");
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
    restore_bottom_console();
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
    scan_dir(PHOTO_ROOT, 0);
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

// One touch button: 3 console rows tall (24 px), full width.
static void draw_button(const char *label, bool highlighted)
{
    printf("+----------------------------+\n");
    printf("| %s %-24.24s |\n", highlighted ? ">" : " ", label);
    printf("+----------------------------+\n");
}

// Waits for a menu choice. Buttons start at console row first_row on the
// bottom screen. Returns button index, or -1 for B, -2 for START.
// D-pad moves the highlight (kept in *highlight), A activates it.
// Direct shortcut keys are handled by the caller before calling this.
static int wait_button(int count, int first_row, int *highlight)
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
        if (keys & KEY_UP)
        {
            *highlight = (*highlight + count - 1) % count;
            return -3; // redraw
        }
        if (keys & KEY_DOWN)
        {
            *highlight = (*highlight + 1) % count;
            return -3;
        }
        if (keys & KEY_A)
            return *highlight;

        int tx, ty;
        if (touch_tap(&tx, &ty))
        {
            int row = ty / 8;
            int index = (row - first_row) / 3;
            if (index >= 0 && index < count)
            {
                *highlight = index;
                return index;
            }
        }
    }
}

static bool confirm_upload(int count)
{
    int highlight = 0;
    while (1)
    {
        consoleSelect(&topScreen);
        consoleClear();
        printf("Upload %d photo%s?\n\n", count, count == 1 ? "" : "s");
        printf("Server:\n%s\n\n", cfg_server);
        printf("A: Upload    B: Cancel\n");

        consoleSelect(&bottomScreen);
        consoleClear();
        printf("\n");
        draw_button("Upload", highlight == 0);
        draw_button("Cancel", highlight == 1);

        int choice = wait_button(2, 1, &highlight);
        if (choice == -3)
            continue;
        return choice == 0;
    }
}

static void sync_selected(void)
{
    Server srv;
    if (!parse_server(cfg_server, &srv))
    {
        consoleSelect(&topScreen);
        consoleClear();
        printf("Saved server address is bad:\n%s\n\n", cfg_server);
        printf("Use Setup to pair again.\n");
        return;
    }

    int total = selected_count();
    if (total == 0)
        return;
    if (!confirm_upload(total))
        return;

    consoleSelect(&bottomScreen);
    consoleClear();
    printf("\n\n\n\n\n\n\n\n");
    draw_button("Cancel upload", true);

    consoleSelect(&topScreen);
    consoleClear();
    printf("Uploading to %s\n\n", cfg_server);

    int done = 0, uploaded = 0, failed = 0;
    bool cancelled = false;
    for (int i = 0; i < photo_count && !cancelled; i++)
    {
        if (!photo_selected[i])
            continue;

        const char *name = strrchr(photo_paths[i], '/');
        printf("[%d/%d] %s ... ", done + 1, total,
               name ? name + 1 : photo_paths[i]);

        int status = immich_upload(&srv, photo_paths[i]);
        if (status == 200 || status == 201)
        {
            printf("%s\n", status == 200 ? "already there" : "done");
            mark_uploaded(photo_paths[i], photo_sizes[i]);
            photo_is_new[i] = false;
            uploaded++;
        }
        else
        {
            printf("FAILED (HTTP %d)\n", status);
            failed++;
        }
        done++;

        // Cancel between photos: B or tap the bottom button.
        scanKeys();
        int tx, ty;
        if ((keysDown() & KEY_B) || touch_tap(&tx, &ty))
            cancelled = true;
        wait_vblank();
    }

    printf("\n%s\n", cancelled ? "Cancelled." : "Finished.");
    printf("Uploaded: %d  Failed: %d\n", uploaded, failed);
    if (done < total)
        printf("Not attempted: %d\n", total - done);
    printf("\nPress A or tap to continue.\n");

    while (1)
    {
        wait_vblank();
        scanKeys();
        int tx, ty;
        if ((keysDown() & (KEY_A | KEY_B | KEY_START)) || touch_tap(&tx, &ty))
            break;
    }
}

// ------------------------------------------------------------------ preview

// JPEG preview on the top screen via TJpgDec (vendored, ChaN). DSi photos
// are 640x480; scale 2 gives 160x120, centered in 256x192.
static FILE *preview_file;
static uint16_t *preview_gfx;
static int preview_ox, preview_oy;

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
    int w = rect->right - rect->left + 1;
    for (int y = rect->top; y <= rect->bottom; y++)
    {
        for (int x = rect->left; x <= rect->right; x++)
        {
            uint16_t px = *src++;
            int dx = preview_ox + x;
            int dy = preview_oy + y;
            if (dx < 0 || dx >= 256 || dy < 0 || dy >= 192)
                continue;
            // RGB565 to DS BGR555 with alpha bit
            uint16_t r = (px >> 11) & 31;
            uint16_t g = (px >> 6) & 31;
            uint16_t b = px & 31;
            preview_gfx[dy * 256 + dx] = 0x8000 | (b << 10) | (g << 5) | r;
        }
        (void)w;
    }
    return 1;
}

static void restore_top_console(void)
{
    vramSetBankB(VRAM_B_LCD);
    videoSetMode(MODE_0_2D);
    vramSetBankA(VRAM_A_MAIN_BG);
    consoleInit(&topScreen, 0, BgType_Text4bpp, BgSize_T_256x256, 31, 0,
                true, true);
}

// Preview mode: bitmap layer over the top console. Image occupies the top
// 120 rows, transparent below so squished info text shows through.
static int preview_shown_index = -1;

static void preview_mode_enter(void)
{
    videoSetMode(MODE_5_2D);
    vramSetBankA(VRAM_A_MAIN_BG);
    consoleInit(&topScreen, 0, BgType_Text4bpp, BgSize_T_256x256, 31, 0,
                true, true);
    // Bitmap in VRAM bank B (128 KB in), console stays in bank A: no overlap.
    vramSetBankB(VRAM_B_MAIN_BG_0x06020000);
    int bg = bgInit(3, BgType_Bmp16, BgSize_B16_256x256, 8, 0);
    bgSetPriority(bg, 0);
    bgSetPriority(0, 3);
    preview_gfx = bgGetGfxPtr(bg);
    for (int i = 0; i < 256 * 192; i++)
        preview_gfx[i] = 0; // transparent
    preview_shown_index = -1;
}

static void preview_mode_exit(void)
{
    restore_top_console();
    preview_shown_index = -1;
}

// Decodes photo index into the top 120 rows. No-op if already shown.
static void preview_mode_show(int index)
{
    if (index == preview_shown_index)
        return;
    preview_shown_index = index;

    for (int y = 0; y < 120; y++)
        for (int x = 0; x < 256; x++)
            preview_gfx[y * 256 + x] = 0x8000; // opaque black

    preview_file = fopen(photo_paths[index], "rb");
    if (preview_file == NULL)
        return;
    static uint8_t work[4096];
    JDEC jd;
    if (jd_prepare(&jd, preview_input, work, sizeof(work), NULL) == JDR_OK)
    {
        int scale = 0;
        while (((jd.width >> scale) > 256 || (jd.height >> scale) > 120) &&
               scale < 3)
            scale++;
        preview_ox = (256 - (jd.width >> scale)) / 2;
        preview_oy = (120 - (jd.height >> scale)) / 2;
        jd_decomp(&jd, preview_output, scale);
    }
    fclose(preview_file);
    preview_file = NULL;
}

// Photo picker: tap rows to toggle, D-pad + A also works.
static void photo_picker(void)
{
    int new_count = scan_photos();
    int highlight = 0;
    int window_start = 0;
    bool preview_on = false;
    const int window_size = 8;

    while (1)
    {
        if (highlight < window_start)
            window_start = highlight;
        if (highlight >= window_start + window_size)
            window_start = highlight - window_size + 1;

        consoleSelect(&topScreen);
        consoleClear();
        if (preview_on && photo_count > 0)
        {
            // Rows 0-14 sit under the preview image; info squished below.
            for (int i = 0; i < 15; i++)
                printf("\n");
            const char *name = strrchr(photo_paths[highlight], '/');
            printf("%s  %ld KB  %s\n", name ? name + 1 : photo_paths[highlight],
                   photo_sizes[highlight] / 1024,
                   photo_is_new[highlight] ? "new" : "uploaded");
            printf("On SD: %d  New: %d  Sel: %d\n", photo_count, new_count,
                   selected_count());
            printf("SELECT: preview off\n");
            printf("START: Upload  B: Back\n");
            preview_mode_show(highlight);
        }
        else
        {
            printf("Choose photos\n\n");
            printf("On SD: %d   New: %d\n", photo_count, new_count);
            printf("Selected: %d\n\n", selected_count());
            if (photo_count > 0)
            {
                const char *name = strrchr(photo_paths[highlight], '/');
                printf("%s\n", name ? name + 1 : photo_paths[highlight]);
                printf("%ld KB, %s\n", photo_sizes[highlight] / 1024,
                       photo_is_new[highlight] ? "new" : "already uploaded");
            }
            else
            {
                printf("No photos in %s\n", PHOTO_ROOT);
                printf("Save photos to SD in the\nCamera app first.\n");
            }
            printf("\nTap checkbox to select.\n");
            printf("SELECT: preview on\n");
            printf("START: Upload  B: Back\n");
        }

        consoleSelect(&bottomScreen);
        consoleClear();
        printf("Photos (%d selected)\n\n", selected_count());
        for (int row = 0; row < window_size; row++)
        {
            int i = window_start + row;
            if (i >= photo_count)
            {
                printf("\n\n");
                continue;
            }
            const char *name = strrchr(photo_paths[i], '/');
            printf("%s[%c] %-20.20s%s\n\n", i == highlight ? ">" : " ",
                   photo_selected[i] ? 'x' : ' ',
                   name ? name + 1 : photo_paths[i],
                   photo_is_new[i] ? "" : " done");
        }
        printf("[Upload][All new][None][Back]\n");
        printf("L/R: page\n");

        wait_vblank();
        scanKeys();
        u16 keys = keysDown();

        if (keys & KEY_SELECT)
        {
            preview_on = !preview_on;
            if (preview_on)
                preview_mode_enter();
            else
                preview_mode_exit();
        }
        if (keys & KEY_B)
        {
            if (preview_on)
                preview_mode_exit();
            return;
        }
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
        if ((keys & KEY_X) && photo_count > 0)
        {
            preview_on = !preview_on;
            if (preview_on)
                preview_mode_enter();
            else
                preview_mode_exit();
        }
        if (keys & KEY_START)
        {
            if (preview_on)
            {
                preview_mode_exit();
                preview_on = false;
            }
            sync_selected();
            new_count = 0;
            for (int i = 0; i < photo_count; i++)
                if (photo_is_new[i])
                    new_count++;
        }

        int tx, ty;
        if (touch_tap(&tx, &ty))
        {
            int row = ty / 8;
            if (row >= 2 && row < 2 + window_size * 2)
            {
                int i = window_start + (row - 2) / 2;
                if (i < photo_count)
                {
                    if (tx < 40)
                    {
                        highlight = i;
                        photo_selected[i] = !photo_selected[i];
                    }
                    else
                    {
                        highlight = i;
                    }
                }
            }
            else if (row == 18)
            {
                if (tx < 64)
                {
                    if (preview_on)
                    {
                        preview_mode_exit();
                        preview_on = false;
                    }
                    sync_selected();
                    new_count = 0;
                    for (int i = 0; i < photo_count; i++)
                        if (photo_is_new[i])
                            new_count++;
                }
                else if (tx < 128)
                {
                    for (int i = 0; i < photo_count; i++)
                        photo_selected[i] = photo_is_new[i];
                }
                else if (tx < 176)
                {
                    for (int i = 0; i < photo_count; i++)
                        photo_selected[i] = false;
                }
                else
                {
                    if (preview_on)
                        preview_mode_exit();
                    return;
                }
            }
        }
    }
}

static void test_connection(void)
{
    consoleSelect(&topScreen);
    consoleClear();
    printf("Testing %s ...\n\n", cfg_server);

    Server srv;
    if (!parse_server(cfg_server, &srv))
    {
        printf("Bad server address.\n");
        return;
    }

    int sfd = connect_server(&srv);
    if (sfd < 0)
    {
        printf("Cannot reach the server.\n");
        printf("Check the address and that\nImmich is running.\n");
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

    if (status == 200)
        printf("Server is up. Immich answered.\n");
    else
        printf("Server answered HTTP %d.\n", status);
    printf("\nPress A or tap to continue.\n");

    while (1)
    {
        wait_vblank();
        scanKeys();
        int tx, ty;
        if ((keysDown() & (KEY_A | KEY_B)) || touch_tap(&tx, &ty))
            break;
    }
}

static void unpair(void)
{
    int highlight = 1; // default to Cancel, destructive action
    while (1)
    {
        consoleSelect(&topScreen);
        consoleClear();
        printf("Forget this Immich server?\n\n");
        printf("%s\n\n", cfg_server);
        printf("Upload history is kept.\n");
        printf("The API key stays valid in\nImmich until revoked there.\n");

        consoleSelect(&bottomScreen);
        consoleClear();
        printf("\n");
        draw_button("Yes, unpair", highlight == 0);
        draw_button("Cancel", highlight == 1);

        int choice = wait_button(2, 1, &highlight);
        if (choice == -3)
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

// --------------------------------------------------------------------- main

int main(int argc, char **argv)
{
    videoSetMode(MODE_0_2D);
    videoSetModeSub(MODE_0_2D);
    vramSetBankA(VRAM_A_MAIN_BG);
    vramSetBankC(VRAM_C_SUB_BG);

    consoleInit(&topScreen, 0, BgType_Text4bpp, BgSize_T_256x256, 31, 0,
                true, true);
    consoleInit(&bottomScreen, 0, BgType_Text4bpp, BgSize_T_256x256, 31, 3,
                false, true);

    consoleSelect(&topScreen);
    printf("DSimmich\n");
    printf("DSi photos to Immich\n\n");

    if (!isDSiMode())
        printf("Warning: DS mode.\nWPA2 and SD need DSi mode.\n\n");

    if (!fatInitDefault())
    {
        printf("Cannot read the SD card.\n");
        printf("Launch from the SD card\nin DSi mode.\n");
        goto exit_loop;
    }

    printf("Initializing Wi-Fi...\n");
    if (!Wifi_InitDefault(INIT_ONLY | WIFI_ATTEMPT_DSI_MODE))
    {
        printf("Cannot initialize Wi-Fi.\n");
        goto exit_loop;
    }

    if (!wifi_connect())
        goto exit_loop;

    load_config();

    {
        static const char *labels[] = {
            "Sync new photos",
            "Choose photos",
            "Test connection",
            "Setup / pairing",
            "Unpair",
            "Exit",
        };
        const int count = 6;
        int highlight = 0;

        while (1)
        {
            bool have_config = cfg_server[0] != '\0';
            int new_count = have_config ? scan_photos() : 0;

            consoleSelect(&topScreen);
            consoleClear();
            printf("DSimmich\n\n");
            if (have_config)
            {
                printf("Server:\n%s\n\n", cfg_server);
                printf("Photos on SD: %d\n", photo_count);
                printf("New, not uploaded: %d\n", new_count);
            }
            else
            {
                printf("Not set up yet.\n\n");
                printf("Tap Setup / pairing to\nconnect your Immich server.\n");
            }
            printf("\nTap a button, or D-pad + A.\n");

            consoleSelect(&bottomScreen);
            consoleClear();
            for (int i = 0; i < count; i++)
                draw_button(labels[i], i == highlight);

            int choice = wait_button(count, 0, &highlight);
            if (choice == -3)
                continue;
            if (choice == -2 || choice == 5)
                break;
            if (choice < 0)
                continue;

            consoleSelect(&topScreen);
            consoleClear();

            if (choice == 3)
            {
                pairing_mode();
                continue;
            }
            if (!have_config)
            {
                printf("Set up first.\n\n");
                printf("Tap Setup / pairing.\n");
                printf("\nPress A or tap.\n");
                while (1)
                {
                    wait_vblank();
                    scanKeys();
                    int tx, ty;
                    if ((keysDown() & KEY_A) || touch_tap(&tx, &ty))
                        break;
                }
                continue;
            }

            switch (choice)
            {
                case 0: // Sync new: preselect new, confirm, upload
                    scan_photos();
                    if (selected_count() == 0)
                    {
                        printf("Nothing new to upload.\n");
                        printf("All %d photos are already\nin Immich.\n",
                               photo_count);
                        printf("\nPress A or tap.\n");
                        while (1)
                        {
                            wait_vblank();
                            scanKeys();
                            int tx, ty;
                            if ((keysDown() & KEY_A) || touch_tap(&tx, &ty))
                                break;
                        }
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
    consoleSelect(&topScreen);
    printf("\nPress START to exit.\n");
    while (1)
    {
        wait_vblank();
        scanKeys();
        if (keysDown() & KEY_START)
            break;
    }
    return 0;
}
