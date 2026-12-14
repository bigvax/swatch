#define _GNU_SOURCE
#include "live.h"
#include "lan.h"

#ifdef _WIN32
#include <winsock2.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif
#include <curl/curl.h>
#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/event.h>
#include <event2/http.h>
#include <event2/keyvalq_struct.h>
#include <event2/util.h>
#include <glib.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define LIVE_PATH "/__swatch/"
#define BUFFER_HIGH (1024U * 1024)
#define HTML_LIMIT (8U * 1024 * 1024)
#define INVALID_SIGNAL ((evutil_socket_t)EVUTIL_INVALID_SOCKET)

struct subscription {
    struct live_server *server;
    struct evhttp_request *request;
    GList *link;
};

struct transfer {
    struct live_server *server;
    struct evhttp_request *request;
    const char *origin, *upstream;
    CURL *easy;
    struct curl_slist *headers;
    struct evkeyvalq response;
    struct evbuffer *body;
    long status;
    uint64_t revision;
    bool fresh, decode, html, started, paused;
    GList *link;
};

struct lan_listener {
    uint32_t address, mask;
    char host[16];
};

struct live_server {
    struct event_base *loop;
    struct evhttp *http;
    struct event *wake, *timer, *heartbeat;
    CURLM *multi;
    char *upstream, *origin;
    GHashTable *routes;
    unsigned port;
    evutil_socket_t signal[2];
    GThread *thread;
    bool curl_initialized, static_site;
    atomic_int pending;
    _Atomic(char *) error;
    uint64_t revision, first_revision, last_page;
    GQueue transfers, subscriptions;
    GArray *lan;
};

static const char client[] =
    "(() => {\n"
    "  const revision = document.currentScript.dataset.revision;\n"
    "  const changes = new EventSource('" LIVE_PATH "events?' + revision);\n"
    "  const replacements = new Set();\n"
    "  changes.addEventListener('css', (event) => {\n"
    "    for (const link of replacements) link.remove();\n"
    "    replacements.clear();\n"
    "    for (const current of document.querySelectorAll('link[rel~=stylesheet][href]')) {\n"
    "      if (current.disabled) continue;\n"
    "      const url = new URL(current.href);\n"
    "      if (url.origin !== location.origin) continue;\n"
    "      url.searchParams.set('_swatch', event.lastEventId);\n"
    "      const next = current.cloneNode();\n"
    "      next.href = url.href;\n"
    "      next.addEventListener('load', () => {\n"
    "        if (replacements.delete(next)) current.remove();\n"
    "      }, { once: true });\n"
    "      next.addEventListener('error', () => {\n"
    "        replacements.delete(next);\n"
    "        next.remove();\n"
    "      }, { once: true });\n"
    "      replacements.add(next);\n"
    "      current.after(next);\n"
    "    }\n"
    "  });\n"
    "  changes.addEventListener('soft', () => { changes.close(); location.reload(); });\n"
    "})();\n";

static void send_text(struct evhttp_request *request, const char *type, const char *text)
{
    struct evbuffer *body = evbuffer_new();
    if (!body) {
        evhttp_send_error(request, 500, NULL);
        return;
    }
    evhttp_add_header(evhttp_request_get_output_headers(request), "Content-Type", type);
    evhttp_add_header(evhttp_request_get_output_headers(request), "Cache-Control", "no-store");
    evbuffer_add(body, text, strlen(text));
    evhttp_send_reply(request, 200, NULL, body);
    evbuffer_free(body);
}

static void send_event(struct subscription *subscription, const char *message)
{
    struct evbuffer *body = evbuffer_new();
    if (body) {
        evbuffer_add(body, message, strlen(message));
        evhttp_send_reply_chunk(subscription->request, body);
        evbuffer_free(body);
    }
}

static void send_reload(struct subscription *subscription, enum reload_kind kind)
{
    char message[96];
    snprintf(message, sizeof message, "id: %" PRIu64 "\nevent: %s\ndata: reload\n\n",
             subscription->server->revision, kind == RELOAD_PAGE ? "soft" : "css");
    send_event(subscription, message);
}

static void free_request_later(evutil_socket_t fd, short flags, void *request)
{
    (void)fd;
    (void)flags;
    evhttp_request_free(request);
}

static void discard_closed_request(struct live_server *server, struct evhttp_request *request)
{
    if (!evhttp_request_get_connection(request)) {
        evhttp_request_free(request);
        return;
    }
    const struct timeval immediately = {0};
    event_base_once(server->loop, -1, EV_TIMEOUT, free_request_later, request, &immediately);
}

static void client_left(struct evhttp_connection *connection, void *argument)
{
    (void)connection;
    struct subscription *subscription = argument;
    g_queue_delete_link(&subscription->server->subscriptions, subscription->link);
    discard_closed_request(subscription->server, subscription->request);
    free(subscription);
}

static void subscribe(struct live_server *server, struct evhttp_request *request, const char *query)
{
    struct subscription *subscription = calloc(1, sizeof *subscription);
    if (!subscription) {
        evhttp_send_error(request, 500, NULL);
        return;
    }
    subscription->server = server;
    subscription->request = request;
    g_queue_push_head(&server->subscriptions, subscription);
    subscription->link = g_queue_peek_head_link(&server->subscriptions);
    evhttp_request_own(request);
    struct evhttp_connection *connection = evhttp_request_get_connection(request);
    evhttp_connection_set_closecb(connection, client_left, subscription);
    struct evkeyvalq *headers = evhttp_request_get_output_headers(request);
    evhttp_add_header(headers, "Content-Type", "text/event-stream");
    evhttp_add_header(headers, "Cache-Control", "no-store");
    evhttp_send_reply_start(request, 200, NULL);
    send_event(subscription, ": Swatch\n\n");
    const char *last_event = evhttp_find_header(evhttp_request_get_input_headers(request), "Last-Event-ID");
    const char *seen = last_event && *last_event ? last_event : query;
    if (seen && *seen && strspn(seen, "0123456789") == strlen(seen)) {
        uint64_t revision = strtoull(seen, NULL, 10);
        if (revision != server->revision)
            send_reload(subscription, revision < server->first_revision || revision > server->revision ||
                        revision < server->last_page ? RELOAD_PAGE : RELOAD_CSS);
    }
}

static void pulse(evutil_socket_t fd, short flags, void *argument)
{
    (void)fd;
    (void)flags;
    struct live_server *server = argument;
    for (GList *node = server->subscriptions.head; node; node = node->next)
        send_event(node->data, ": Swatch\n\n");
}

static void wake_up(evutil_socket_t fd, short flags, void *argument)
{
    (void)flags;
    struct live_server *server = argument;
    char buffer[256];
    ev_ssize_t n;
    while ((n = recv(fd, buffer, sizeof buffer, 0)) > 0)
        ;
    if (n == 0) {
        event_base_loopbreak(server->loop);
        return;
    }
    int pending = atomic_exchange(&server->pending, RELOAD_NONE);
    if (pending == RELOAD_NONE)
        return;
    server->revision++;
    if (pending == RELOAD_PAGE)
        server->last_page = server->revision;
    for (GList *node = server->subscriptions.head; node; node = node->next)
        send_reload(node->data, pending);
}

static bool named_token(const char *list, const char *name)
{
    size_t length = strlen(name);
    if (!list)
        return false;
    while (*list) {
        list += strspn(list, ", \t");
        size_t token = strcspn(list, ", \t");
        if (token == length && strncasecmp(list, name, length) == 0)
            return true;
        list += token;
    }
    return false;
}

static bool hop_header(const struct evkeyvalq *headers, const char *name)
{
    const char *const hop[] = {"Connection", "Proxy-Connection", "Keep-Alive", "TE", "Trailer",
                              "Transfer-Encoding", "Upgrade", "Proxy-Authenticate", "Proxy-Authorization"};
    for (size_t i = 0; i < sizeof hop / sizeof hop[0]; i++)
        if (strcasecmp(name, hop[i]) == 0)
            return true;
    return named_token(evhttp_find_header(headers, "Connection"), name);
}

static bool media_type(const char *value, const char *type)
{
    size_t size = strlen(type);
    return value && strncasecmp(value, type, size) == 0 &&
        (!value[size] || value[size] == ';' || value[size] == ' ');
}

static bool origin_prefix(const char *url, const char *origin)
{
    size_t size = strlen(origin);
    return strncasecmp(url, origin, size) == 0 &&
           (!url[size] || strchr("/?#", url[size]) != NULL);
}

static const char *const methods[] = {
    [EVHTTP_REQ_GET] = "GET", [EVHTTP_REQ_POST] = "POST", [EVHTTP_REQ_HEAD] = "HEAD",
    [EVHTTP_REQ_PUT] = "PUT", [EVHTTP_REQ_DELETE] = "DELETE",
    [EVHTTP_REQ_OPTIONS] = "OPTIONS", [EVHTTP_REQ_PATCH] = "PATCH"
};

static void remove_transfer(struct transfer *transfer)
{
    g_queue_delete_link(&transfer->server->transfers, transfer->link);
    if (transfer->easy) {
        curl_multi_remove_handle(transfer->server->multi, transfer->easy);
        curl_easy_cleanup(transfer->easy);
    }
    curl_slist_free_all(transfer->headers);
    evhttp_clear_headers(&transfer->response);
    if (transfer->body)
        evbuffer_free(transfer->body);
    free(transfer);
}

static void transfer_closed(struct evhttp_connection *connection, void *argument)
{
    (void)connection;
    struct transfer *transfer = argument;
    discard_closed_request(transfer->server, transfer->request);
    remove_transfer(transfer);
}

static size_t receive_header(char *line, size_t size, size_t count, void *argument)
{
    struct transfer *transfer = argument;
    size_t length = size * count;
    if (length >= 5 && memcmp(line, "HTTP/", 5) == 0) {
        evhttp_clear_headers(&transfer->response);
        const char *space = memchr(line, ' ', length);
        transfer->status = space ? strtol(space + 1, NULL, 10) : 0;
        return length;
    }
    char *colon = memchr(line, ':', length);
    if (!colon)
        return length;
    char *name = g_strndup(line, (size_t)(colon - line));
    const char *value = colon + 1;
    const char *end = line + length;
    while (value < end && (*value == ' ' || *value == '\t'))
        value++;
    while (end > value && strchr("\r\n \t", end[-1]))
        end--;
    char *copy = g_strndup(value, (size_t)(end - value));
    evhttp_add_header(&transfer->response, name, copy);
    g_free(name);
    g_free(copy);
    return length;
}

static void response_headers(struct transfer *transfer, bool changes_body)
{
    struct evkeyvalq *out = evhttp_request_get_output_headers(transfer->request);
    const char *type = evhttp_find_header(&transfer->response, "Content-Type");
    bool fresh = media_type(type, "text/html") || media_type(type, "text/css");
    for (struct evkeyval *header = transfer->response.tqh_first; header; header = header->next.tqe_next) {
        const char *name = header->key, *value = header->value;
        if (hop_header(&transfer->response, name) ||
            (changes_body && (!strcasecmp(name, "Content-Length") ||
                              !strcasecmp(name, "Content-MD5") || !strcasecmp(name, "Digest"))) ||
            (transfer->decode && evhttp_request_get_command(transfer->request) != EVHTTP_REQ_HEAD &&
             !strcasecmp(name, "Content-Encoding")) ||
            (fresh && (!strcasecmp(name, "Cache-Control") || !strcasecmp(name, "Expires") ||
                       !strcasecmp(name, "ETag") || !strcasecmp(name, "Last-Modified"))))
            continue;
        if (!strcasecmp(name, "Location") && origin_prefix(value, transfer->origin)) {
            char *location;
            const char *host = evhttp_find_header(evhttp_request_get_input_headers(transfer->request), "Host");
            const char *target = value + strlen(transfer->origin);
            if (origin_prefix(value, transfer->upstream))
                target = value + strlen(transfer->upstream);
            if (asprintf(&location, "http://%s%s%s", host,
                         *target == '/' ? "" : "/", target) >= 0) {
                evhttp_add_header(out, name, location);
                free(location);
            }
        } else
            evhttp_add_header(out, name, value);
    }
    if (fresh)
        evhttp_add_header(out, "Cache-Control", "no-store");
}

static size_t receive_body(char *data, size_t size, size_t count, void *argument)
{
    struct transfer *transfer = argument;
    size_t length = size * count;
    struct evhttp_connection *connection = evhttp_request_get_connection(transfer->request);
    if (!connection)
        return 0;
    bool html = transfer->status >= 200 && transfer->status != 206 &&
        media_type(evhttp_find_header(&transfer->response, "Content-Type"), "text/html");
    if (!transfer->started && html && evbuffer_get_length(transfer->body) + length <= HTML_LIMIT) {
        transfer->html = true;
        return evbuffer_add(transfer->body, data, length) == 0 ? length : 0;
    }

    struct bufferevent *bev = evhttp_connection_get_bufferevent(connection);
    if (evbuffer_get_length(bufferevent_get_output(bev)) > BUFFER_HIGH) {
        transfer->paused = true;
        return CURL_WRITEFUNC_PAUSE;
    }
    if (!transfer->started) {
        response_headers(transfer, transfer->decode &&
                         evhttp_find_header(&transfer->response, "Content-Encoding"));
        evhttp_send_reply_start(transfer->request, (int)transfer->status, NULL);
        transfer->started = true;
    }
    if (evbuffer_add(transfer->body, data, length) != 0)
        return 0;
    evhttp_send_reply_chunk(transfer->request, transfer->body);
    return length;
}

static struct evbuffer *inject_script(struct transfer *transfer)
{
    struct evbuffer *body = transfer->body;
    size_t length = evbuffer_get_length(body);
    const unsigned char *data = evbuffer_pullup(body, -1);
    if (!data)
        return NULL;
    size_t position = length;
    for (size_t end = length; end >= 7; end--) {
        if (strncasecmp((const char *)data + end - 7, "</body>", 7) == 0) {
            position = end - 7;
            break;
        }
    }
    struct evbuffer *edited = evbuffer_new();
    if (!edited)
        return NULL;
    evbuffer_remove_buffer(body, edited, position);
    evbuffer_add_printf(edited, "<script src=\"" LIVE_PATH "client.js\" data-revision=\"%" PRIu64 "\"></script>",
                        transfer->revision);
    evbuffer_add_buffer(edited, body);
    return edited;
}

static void complete(struct transfer *transfer, CURLcode result)
{
    struct evhttp_request *request = transfer->request;
    struct evhttp_connection *connection = evhttp_request_get_connection(request);
    if (connection && (result != CURLE_OK || transfer->status < 200 || transfer->status >= 500)) {
        char *error = result != CURLE_OK ? g_strdup(curl_easy_strerror(result)) :
            g_strdup_printf("Сервер вернул HTTP %ld.", transfer->status < 200 ? 502 : transfer->status);
        g_free(atomic_exchange(&transfer->server->error, error));
    }
    if (!connection) {
        evhttp_request_free(request);
    } else {
        evhttp_connection_set_closecb(connection, NULL, NULL);
        if (transfer->started && result != CURLE_OK) {
            evhttp_connection_free(connection);
            evhttp_request_free(request);
        } else if (transfer->started) {
            evhttp_send_reply_end(request);
        } else if (result != CURLE_OK || transfer->status < 200) {
            evhttp_send_error(request, result == CURLE_OPERATION_TIMEDOUT ? 504 : 502, NULL);
        } else {
            struct evbuffer *edited = transfer->html ? inject_script(transfer) : NULL;
            response_headers(transfer, edited || (transfer->decode &&
                             evhttp_find_header(&transfer->response, "Content-Encoding")));
            evhttp_send_reply(request, (int)transfer->status, NULL, edited ?: transfer->body);
            if (edited)
                evbuffer_free(edited);
        }
    }
    remove_transfer(transfer);
}

static void perform(evutil_socket_t fd, short flags, void *argument)
{
    (void)fd;
    (void)flags;
    struct live_server *server = argument;
    for (GList *node = server->transfers.head; node; node = node->next) {
        struct transfer *transfer = node->data;
        if (!transfer->paused)
            continue;
        struct evhttp_connection *connection = evhttp_request_get_connection(transfer->request);
        if (!connection || evbuffer_get_length(bufferevent_get_output(
                               evhttp_connection_get_bufferevent(connection))) <= BUFFER_HIGH / 2) {
            transfer->paused = false;
            curl_easy_pause(transfer->easy, CURLPAUSE_CONT);
        }
    }
    int running, remaining;
    curl_multi_perform(server->multi, &running);
    CURLMsg *message;
    while ((message = curl_multi_info_read(server->multi, &remaining))) {
        if (message->msg == CURLMSG_DONE) {
            struct transfer *finished = NULL;
            curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE, &finished);
            complete(finished, message->data.result);
        }
    }
    if (!g_queue_is_empty(&server->transfers)) {
        const struct timeval delay = {.tv_usec = 15000};
        evtimer_add(server->timer, &delay);
    }
}

static bool add_header(struct transfer *transfer, const char *name, const char *value)
{
    char *line;
    if (asprintf(&line, *value ? "%s: %s" : "%s;", name, value) < 0)
        return false;
    struct curl_slist *list = curl_slist_append(transfer->headers, line);
    free(line);
    if (!list)
        return false;
    transfer->headers = list;
    return true;
}

static bool forward_headers(struct transfer *transfer, const char *uri)
{
    struct evkeyvalq *incoming = evhttp_request_get_input_headers(transfer->request);
    const char *accept = evhttp_find_header(incoming, "Accept");
    const char *destination = evhttp_find_header(incoming, "Sec-Fetch-Dest");
    bool range = evhttp_find_header(incoming, "Range") != NULL;
    size_t path_length = strcspn(uri, "?");
    transfer->fresh = !range && ((path_length >= 4 && !strncasecmp(uri + path_length - 4, ".css", 4)) ||
                      (destination && (!strcmp(destination, "style") || !strcmp(destination, "document"))) ||
                      (accept && strstr(accept, "text/html")));
    transfer->decode = !range;
    char preview[64], loopback[64], localhost[64];
    snprintf(preview, sizeof preview, "http://%s", evhttp_find_header(incoming, "Host"));
    snprintf(loopback, sizeof loopback, "http://127.0.0.1:%u", transfer->server->port);
    snprintf(localhost, sizeof localhost, "http://localhost:%u", transfer->server->port);
    for (struct evkeyval *header = incoming->tqh_first; header; header = header->next.tqe_next) {
        const char *name = header->key, *value = header->value;
        if (hop_header(incoming, name) || !strcasecmp(name, "Host") ||
            !strcasecmp(name, "Content-Length") || !strcasecmp(name, "Accept-Encoding") ||
            (transfer->fresh && (!strcasecmp(name, "If-None-Match") ||
                                 !strcasecmp(name, "If-Modified-Since") || !strcasecmp(name, "Cache-Control"))))
            continue;
        const char *local = origin_prefix(value, preview) ? preview :
                            origin_prefix(value, loopback) ? loopback :
                            origin_prefix(value, localhost) ? localhost : NULL;
        if (local && (!strcasecmp(name, "Origin") || !strcasecmp(name, "Referer"))) {
            char *rewritten;
            if (asprintf(&rewritten, "%s%s", transfer->origin, value + strlen(local)) < 0)
                return false;
            bool ok = add_header(transfer, name, rewritten);
            free(rewritten);
            if (!ok)
                return false;
        } else if (!add_header(transfer, name, value))
            return false;
    }
    return !transfer->fresh || add_header(transfer, "Cache-Control", "no-cache");
}

static void proxy(struct live_server *server, struct evhttp_request *request, const char *uri, const char *route_origin)
{
    if (!uri || uri[0] != '/' || !strncmp(uri, "//", 2)) {
        evhttp_send_error(request, 400, NULL);
        return;
    }
    struct transfer *transfer = calloc(1, sizeof *transfer);
    if (!transfer) {
        evhttp_send_error(request, 500, NULL);
        return;
    }
    transfer->server = server;
    // Each transfer keeps its own destination, including for redirects and Origin.
    transfer->origin = route_origin ? route_origin : server->origin;
    transfer->upstream = route_origin ? route_origin : server->upstream;
    transfer->request = request;
    transfer->revision = server->revision;
    transfer->easy = curl_easy_init();
    transfer->body = evbuffer_new();
    transfer->response.tqh_last = &transfer->response.tqh_first;
    g_queue_push_head(&server->transfers, transfer);
    transfer->link = g_queue_peek_head_link(&server->transfers);
    char *url = NULL;
    if (!transfer->easy || !transfer->body ||
        asprintf(&url, "%s%s", transfer->upstream, uri) < 0 || !forward_headers(transfer, uri))
        goto error;
    CURL *easy = transfer->easy;
    curl_easy_setopt(easy, CURLOPT_URL, url);
    curl_easy_setopt(easy, CURLOPT_PROXY, "");
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(easy, CURLOPT_PATH_AS_IS, 1L);
    curl_easy_setopt(easy, CURLOPT_PRIVATE, transfer);
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, transfer->headers);
    if (transfer->decode)
        curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "identity");
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, receive_header);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, transfer);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, receive_body);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, transfer);
    enum evhttp_cmd_type method = evhttp_request_get_command(request);
    struct evbuffer *input = evhttp_request_get_input_buffer(request);
    size_t bytes = evbuffer_get_length(input);
    if (method == EVHTTP_REQ_HEAD)
        curl_easy_setopt(easy, CURLOPT_NOBODY, 1L);
    else if (bytes || method == EVHTTP_REQ_POST || method == EVHTTP_REQ_PUT || method == EVHTTP_REQ_PATCH) {
        const unsigned char *payload = bytes ? evbuffer_pullup(input, -1) : (const unsigned char *)"";
        if (!payload)
            goto error;
        curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)bytes);
        curl_easy_setopt(easy, CURLOPT_COPYPOSTFIELDS, payload);
    }
    curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, methods[method]);
    if (curl_multi_add_handle(server->multi, easy) != CURLM_OK)
        goto error;
    free(url);
    evhttp_request_own(request);
    evhttp_connection_set_closecb(evhttp_request_get_connection(request), transfer_closed, transfer);
    const struct timeval immediately = {0};
    evtimer_add(server->timer, &immediately);
    return;

error:
    free(url);
    remove_transfer(transfer);
    evhttp_send_error(request, 500, NULL);
}

static bool matches_authority(const char *host, const char *name, unsigned port)
{
    char authority[24];
    snprintf(authority, sizeof authority, "%s:%u", name, port);
    return !strcasecmp(host, authority) || (port == 80 && !strcasecmp(host, name));
}

static bool allowed_host(struct live_server *server, struct evhttp_request *request)
{
    const char *host = evhttp_find_header(evhttp_request_get_input_headers(request), "Host");
    if (!host)
        return false;
    struct evhttp_connection *connection = evhttp_request_get_connection(request);
    evutil_socket_t fd = bufferevent_getfd(evhttp_connection_get_bufferevent(connection));
    struct sockaddr_in local, peer;
    ev_socklen_t length = sizeof local;
    if (getsockname(fd, (struct sockaddr *)&local, &length) < 0 || local.sin_family != AF_INET)
        return false;
    uint32_t address = ntohl(local.sin_addr.s_addr);
    if (address == INADDR_LOOPBACK)
        return matches_authority(host, "127.0.0.1", server->port) || matches_authority(host, "localhost", server->port);

    length = sizeof peer;
    if (!server->lan || getpeername(fd, (struct sockaddr *)&peer, &length) < 0 || peer.sin_family != AF_INET)
        return false;
    uint32_t remote = ntohl(peer.sin_addr.s_addr);
    for (guint i = 0; i < server->lan->len; ++i) {
        const struct lan_listener *listener = &g_array_index(server->lan, struct lan_listener, i);
        if (listener->address == address && matches_authority(host, listener->host, server->port) &&
            lan_is_private(remote) && (remote & listener->mask) == (address & listener->mask))
            return true;
    }
    return false;
}

#include "static_site.h"

static void incoming(struct evhttp_request *request, void *argument)
{
    struct live_server *server = argument;
    if (!allowed_host(server, request)) {
        evhttp_send_error(request, 403, NULL);
        return;
    }
    const char *uri = evhttp_request_get_uri(request);
    enum evhttp_cmd_type method = evhttp_request_get_command(request);
    if (!uri || strncmp(uri, LIVE_PATH, sizeof LIVE_PATH - 1) != 0) {
        if (server->static_site || server->routes) site_reply(server, request, uri);
        else proxy(server, request, uri, NULL);
        return;
    }
    if (method == EVHTTP_REQ_GET && !strcmp(uri, LIVE_PATH "client.js")) {
        send_text(request, "text/javascript; charset=utf-8", client);
    } else if (method == EVHTTP_REQ_GET && !strncmp(uri, LIVE_PATH "events?", sizeof LIVE_PATH "events?" - 1)) {
        subscribe(server, request, uri + sizeof LIVE_PATH "events?" - 1);
    } else {
        evhttp_send_error(request, 404, NULL);
    }
}

static void destroy(struct live_server *server)
{
    struct subscription *subscription;
    while ((subscription = g_queue_pop_head(&server->subscriptions))) {
        struct evhttp_request *request = subscription->request;
        struct evhttp_connection *connection = evhttp_request_get_connection(request);
        if (connection) {
            evhttp_connection_set_closecb(connection, NULL, NULL);
            evhttp_connection_free(connection);
        }
        evhttp_request_free(request);
        free(subscription);
    }
    while (!g_queue_is_empty(&server->transfers)) {
        struct transfer *transfer = g_queue_peek_head(&server->transfers);
        struct evhttp_connection *connection = evhttp_request_get_connection(transfer->request);
        if (connection) {
            evhttp_connection_set_closecb(connection, NULL, NULL);
            evhttp_connection_free(connection);
        }
        evhttp_request_free(transfer->request);
        remove_transfer(transfer);
    }
    if (server->wake)
        event_free(server->wake);
    if (server->timer)
        event_free(server->timer);
    if (server->heartbeat)
        event_free(server->heartbeat);
    if (server->http)
        evhttp_free(server->http);
    if (server->loop)
        event_base_free(server->loop);
    if (server->multi)
        curl_multi_cleanup(server->multi);
    if (server->signal[0] != INVALID_SIGNAL)
        evutil_closesocket(server->signal[0]);
    if (server->signal[1] != INVALID_SIGNAL)
        evutil_closesocket(server->signal[1]);
    if (server->curl_initialized)
        curl_global_cleanup();
    g_free(atomic_load(&server->error));
    if (server->lan)
        g_array_unref(server->lan);
    g_free(server->origin);
    g_clear_pointer(&server->routes, g_hash_table_unref);
    free(server->upstream);
    free(server);
}

static void *serve(void *argument)
{
    struct live_server *server = argument;
    event_base_dispatch(server->loop);
    return NULL;
}

static void bind_lan_address(const char *host, uint32_t address, uint32_t mask, void *data)
{
    struct live_server *server = data;
    for (guint i = 0; i < server->lan->len; ++i)
        if (g_array_index(server->lan, struct lan_listener, i).address == address)
            return;
    if (evhttp_bind_socket(server->http, host, (uint16_t)server->port) < 0) {
        fprintf(stderr, "Live Reload: не удалось открыть %s:%u.\n", host, server->port);
        return;
    }
    struct lan_listener listener = {.address = address, .mask = mask};
    g_strlcpy(listener.host, host, sizeof listener.host);
    g_array_append_val(server->lan, listener);
}

bool live_lan_available(const struct live_server *server)
{
    return server && server->lan && server->lan->len > 0;
}

struct live_server *live_start(const char *upstream, unsigned port, bool lan, bool static_site, GHashTable *routes)
{
    struct live_server *server = calloc(1, sizeof *server);
    if (!server)
        return NULL;
    server->signal[0] = server->signal[1] = INVALID_SIGNAL;
    atomic_init(&server->pending, RELOAD_NONE);
    atomic_init(&server->error, NULL);
    uint32_t random;
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        goto error;
    server->curl_initialized = true;
    evutil_secure_rng_get_bytes(&random, sizeof random);
    server->revision = ((uint64_t)random << 24) | 1;
    server->first_revision = server->revision;
    server->upstream = strdup(upstream);
    server->static_site = static_site;
    server->routes = routes ? g_hash_table_ref(routes) : NULL;
    const char *path = static_site ? NULL : strchr(strstr(upstream, "://") + 3, '/');
    server->origin = path ? g_strndup(upstream, (size_t)(path - upstream)) : g_strdup(upstream);
    server->port = port;
    if (!server->upstream || evutil_socketpair(AF_UNIX, SOCK_STREAM, 0, server->signal) < 0 ||
        evutil_make_socket_nonblocking(server->signal[0]) < 0 ||
        evutil_make_socket_nonblocking(server->signal[1]) < 0 ||
        evutil_make_socket_closeonexec(server->signal[0]) < 0 ||
        evutil_make_socket_closeonexec(server->signal[1]) < 0)
        goto error;
    server->multi = curl_multi_init();
    server->loop = event_base_new();
    if (!server->multi || !server->loop)
        goto error;
    server->http = evhttp_new(server->loop);
    server->wake = event_new(server->loop, server->signal[0], EV_READ | EV_PERSIST, wake_up, server);
    server->timer = evtimer_new(server->loop, perform, server);
    server->heartbeat = event_new(server->loop, -1, EV_PERSIST, pulse, server);
    if (!server->http || !server->wake || !server->timer || !server->heartbeat)
        goto error;
    evhttp_set_gencb(server->http, incoming, server);
    evhttp_set_timeout(server->http, 130);
    evhttp_set_allowed_methods(server->http, EVHTTP_REQ_GET | EVHTTP_REQ_POST | EVHTTP_REQ_HEAD |
                              EVHTTP_REQ_PUT | EVHTTP_REQ_DELETE | EVHTTP_REQ_OPTIONS | EVHTTP_REQ_PATCH);
    if (evhttp_bind_socket(server->http, "127.0.0.1", (uint16_t)port) < 0) {
        perror("Live reload: 127.0.0.1");
        goto error;
    }
    if (lan) {
        server->lan = g_array_new(FALSE, FALSE, sizeof(struct lan_listener));
        lan_foreach_address(bind_lan_address, server);
    }
    const struct timeval interval = {.tv_sec = 15};
    if (event_add(server->wake, NULL) < 0 || event_add(server->heartbeat, &interval) < 0)
        goto error;
    server->thread = g_thread_try_new("swatch-live", serve, server, NULL);
    if (!server->thread)
        goto error;
    return server;

error:
    destroy(server);
    return NULL;
}

const char *live_css_mode(json_object *options, enum css_mode *mode)
{
    json_object *value = NULL;
    *mode = CSS_AUTO;
    if (!json_object_object_get_ex(options, "cssMode", &value))
        return NULL;
    if (json_object_is_type(value, json_type_string)) {
        const char *text = json_object_get_string(value);
        if (strlen(text) == (size_t)json_object_get_string_len(value)) {
            if (!strcmp(text, "auto")) return NULL;
            if (!strcmp(text, "styles")) { *mode = CSS_STYLES; return NULL; }
            if (!strcmp(text, "page")) { *mode = CSS_PAGE; return NULL; }
        }
    }
    return "В liveReload.cssMode укажи auto, styles или page.";
}

enum reload_kind live_css_event(enum css_mode mode, bool compiled)
{
    return mode == CSS_STYLES || (mode == CSS_AUTO && compiled) ? RELOAD_CSS : RELOAD_PAGE;
}

void live_notify(struct live_server *server, enum reload_kind kind)
{
    int pending = atomic_load(&server->pending), requested = kind;
    while (pending < requested && !atomic_compare_exchange_weak(&server->pending, &pending, requested))
        ;
    ev_ssize_t written = send(server->signal[1], "!", 1, 0);
    (void)written;
}

char *live_take_error(struct live_server *server)
{
    return server ? atomic_exchange(&server->error, NULL) : NULL;
}

void live_stop(struct live_server *server)
{
    if (!server)
        return;
    evutil_closesocket(server->signal[1]);
    server->signal[1] = INVALID_SIGNAL;
    g_thread_join(server->thread);
    destroy(server);
}
