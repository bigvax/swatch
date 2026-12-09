#define _GNU_SOURCE
#include "live.h"

#include <curl/curl.h>
#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/event.h>
#include <event2/http.h>
#include <event2/keyvalq_struct.h>
#include <event2/util.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/queue.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#define BUFFER_HIGH (1024U * 1024)
#define HTML_LIMIT (8U * 1024 * 1024)

struct subscription {
    struct live_server *server;
    struct evhttp_request *request;
    LIST_ENTRY(subscription) link;
};

struct transfer {
    struct live_server *server;
    struct evhttp_request *request;
    CURL *easy;
    struct curl_slist *headers;
    struct evkeyvalq response;
    struct evbuffer *body;
    long status;
    uint64_t revision;
    bool fresh, decode, html, started, paused;
    LIST_ENTRY(transfer) link;
};

struct live_server {
    struct event_base *loop;
    struct evhttp *http;
    struct event *wake, *timer, *heartbeat;
    CURLM *multi;
    char *upstream, *origin;
    unsigned port;
    int pipe[2];
    pthread_t thread;
    atomic_int pending;
    uint64_t revision, last_hard;
    LIST_HEAD(, transfer) transfers;
    LIST_HEAD(, subscription) subscriptions;
};

static const char client[] =
    "(() => {\n"
    "  const revision = document.currentScript.dataset.revision;\n"
    "  const changes = new EventSource('" LIVE_PATH "events?' + revision);\n"
    "  changes.addEventListener('soft', () => { changes.close(); location.reload(); });\n"
    "  changes.addEventListener('hard', async () => {\n"
    "    changes.close();\n"
    "    try { await fetch('" LIVE_PATH "hard', { method: 'POST', cache: 'no-store' }); }\n"
    "    finally { location.reload(true); }\n"
    "  });\n"
    "})();\n";

static const char open_page[] =
    "<!doctype html><html data-swatch-open><head><meta charset=\"utf-8\">"
    "<title>Swatch</title>"
    "<noscript><meta http-equiv=\"refresh\" content=\"0;url=/\"></noscript>"
    "</head><body><a href=\"/\">Открыть проект</a>"
    "<script>"
    "const openProject = () => location.replace('/');"
    "setTimeout(() => {"
    "  if (!document.documentElement.hasAttribute('data-swatch-extension')) openProject();"
    "}, 500);"
    "setTimeout(openProject, 5000);"
    "</script></body></html>";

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
    LIST_REMOVE(subscription, link);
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
    LIST_INSERT_HEAD(&server->subscriptions, subscription, link);
    evhttp_request_own(request);
    struct evhttp_connection *connection = evhttp_request_get_connection(request);
    evhttp_connection_set_closecb(connection, client_left, subscription);
    struct evkeyvalq *headers = evhttp_request_get_output_headers(request);
    evhttp_add_header(headers, "Content-Type", "text/event-stream");
    evhttp_add_header(headers, "Cache-Control", "no-store");
    evhttp_send_reply_start(request, 200, NULL);
    send_event(subscription, ": Swatch\n\n");
    if (query && strspn(query, "0123456789") == strlen(query)) {
        uint64_t revision = strtoull(query, NULL, 10);
        if (revision && revision != server->revision)
            send_event(subscription, revision < server->last_hard || revision > server->revision
                       ? "event: hard\ndata: reload\n\n" : "event: soft\ndata: reload\n\n");
    }
}

static void pulse(evutil_socket_t fd, short flags, void *argument)
{
    (void)fd;
    (void)flags;
    struct live_server *server = argument;
    struct subscription *subscription;
    LIST_FOREACH(subscription, &server->subscriptions, link)
        send_event(subscription, ": Swatch\n\n");
}

static void wake_up(evutil_socket_t fd, short flags, void *argument)
{
    (void)flags;
    struct live_server *server = argument;
    char buffer[256];
    ssize_t n;
    while ((n = read(fd, buffer, sizeof buffer)) > 0)
        ;
    if (n == 0) {
        event_base_loopbreak(server->loop);
        return;
    }
    int pending = atomic_exchange(&server->pending, RELOAD_NONE);
    if (pending == RELOAD_NONE)
        return;
    server->revision++;
    if (pending == RELOAD_HARD)
        server->last_hard = server->revision;
    struct subscription *subscription;
    LIST_FOREACH(subscription, &server->subscriptions, link)
        send_event(subscription, pending == RELOAD_HARD ?
                   "event: hard\ndata: reload\n\n" : "event: soft\ndata: reload\n\n");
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
    LIST_REMOVE(transfer, link);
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
    char *name = strndup(line, (size_t)(colon - line));
    const char *value = colon + 1;
    const char *end = line + length;
    while (value < end && (*value == ' ' || *value == '\t'))
        value++;
    while (end > value && strchr("\r\n \t", end[-1]))
        end--;
    char *copy = strndup(value, (size_t)(end - value));
    if (!name || !copy) {
        free(name);
        free(copy);
        return 0;
    }
    evhttp_add_header(&transfer->response, name, copy);
    free(name);
    free(copy);
    return length;
}

static void response_headers(struct transfer *transfer, bool changes_body)
{
    struct evkeyvalq *out = evhttp_request_get_output_headers(transfer->request);
    const char *type = evhttp_find_header(&transfer->response, "Content-Type");
    bool fresh = media_type(type, "text/html") || media_type(type, "text/css");
    struct evkeyval *header;
    TAILQ_FOREACH(header, &transfer->response, next) {
        const char *name = header->key, *value = header->value;
        if (hop_header(&transfer->response, name) ||
            (changes_body && (!strcasecmp(name, "Content-Length") ||
                              !strcasecmp(name, "Content-MD5") || !strcasecmp(name, "Digest"))) ||
            (transfer->decode && evhttp_request_get_command(transfer->request) != EVHTTP_REQ_HEAD &&
             !strcasecmp(name, "Content-Encoding")) ||
            (fresh && (!strcasecmp(name, "Cache-Control") || !strcasecmp(name, "Expires") ||
                       !strcasecmp(name, "ETag") || !strcasecmp(name, "Last-Modified"))))
            continue;
        if (!strcasecmp(name, "Location") && origin_prefix(value, transfer->server->origin)) {
            char *location;
            const char *host = evhttp_find_header(evhttp_request_get_input_headers(transfer->request), "Host");
            const char *target = value + strlen(transfer->server->origin);
            if (origin_prefix(value, transfer->server->upstream))
                target = value + strlen(transfer->server->upstream);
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
    struct transfer *transfer;
    LIST_FOREACH(transfer, &server->transfers, link) {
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
    if (!LIST_EMPTY(&server->transfers)) {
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
    char address[64], localhost[64];
    snprintf(address, sizeof address, "http://127.0.0.1:%u", transfer->server->port);
    snprintf(localhost, sizeof localhost, "http://localhost:%u", transfer->server->port);
    struct evkeyval *header;
    TAILQ_FOREACH(header, incoming, next) {
        const char *name = header->key, *value = header->value;
        if (hop_header(incoming, name) || !strcasecmp(name, "Host") ||
            !strcasecmp(name, "Content-Length") || !strcasecmp(name, "Accept-Encoding") ||
            (transfer->fresh && (!strcasecmp(name, "If-None-Match") ||
                                 !strcasecmp(name, "If-Modified-Since") || !strcasecmp(name, "Cache-Control"))))
            continue;
        const char *local = origin_prefix(value, address) ? address :
                            origin_prefix(value, localhost) ? localhost : NULL;
        if (local && (!strcasecmp(name, "Origin") || !strcasecmp(name, "Referer"))) {
            char *rewritten;
            if (asprintf(&rewritten, "%s%s", transfer->server->origin, value + strlen(local)) < 0)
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

static void proxy(struct live_server *server, struct evhttp_request *request, const char *uri)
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
    transfer->request = request;
    transfer->revision = server->revision;
    transfer->easy = curl_easy_init();
    transfer->body = evbuffer_new();
    TAILQ_INIT(&transfer->response);
    LIST_INSERT_HEAD(&server->transfers, transfer, link);
    char *url = NULL;
    if (!transfer->easy || !transfer->body ||
        asprintf(&url, "%s%s", server->upstream, uri) < 0 || !forward_headers(transfer, uri))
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

static bool allowed_host(struct live_server *server, struct evhttp_request *request)
{
    const char *host = evhttp_find_header(evhttp_request_get_input_headers(request), "Host");
    char address[40], localhost[40];
    snprintf(address, sizeof address, "127.0.0.1:%u", server->port);
    snprintf(localhost, sizeof localhost, "localhost:%u", server->port);
    return host && (!strcasecmp(host, address) || !strcasecmp(host, localhost) ||
           (server->port == 80 && (!strcasecmp(host, "localhost") || !strcmp(host, "127.0.0.1"))));
}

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
        proxy(server, request, uri);
        return;
    }
    if (method == EVHTTP_REQ_GET && !strcmp(uri, LIVE_PATH "client.js")) {
        send_text(request, "text/javascript; charset=utf-8", client);
    } else if (method == EVHTTP_REQ_GET && !strcmp(uri, LIVE_OPEN_PATH)) {
        const char *site = evhttp_find_header(evhttp_request_get_input_headers(request), "Sec-Fetch-Site");
        if (site && strcmp(site, "none") && strcmp(site, "same-origin")) {
            evhttp_send_error(request, 403, NULL);
            return;
        }
        evhttp_add_header(evhttp_request_get_output_headers(request), "Content-Security-Policy",
                          "default-src 'none'; script-src 'unsafe-inline'; frame-ancestors 'none'");
        send_text(request, "text/html; charset=utf-8", open_page);
    } else if (method == EVHTTP_REQ_GET && !strncmp(uri, LIVE_PATH "events?", sizeof LIVE_PATH "events?" - 1)) {
        subscribe(server, request, uri + sizeof LIVE_PATH "events?" - 1);
    } else if (method == EVHTTP_REQ_POST && !strcmp(uri, LIVE_PATH "hard")) {
        const char *site = evhttp_find_header(evhttp_request_get_input_headers(request), "Sec-Fetch-Site");
        if (site && strcmp(site, "same-origin")) {
            evhttp_send_error(request, 403, NULL);
            return;
        }
        struct evkeyvalq *headers = evhttp_request_get_output_headers(request);
        evhttp_add_header(headers, "Clear-Site-Data", "\"cache\"");
        evhttp_add_header(headers, "Cache-Control", "no-store");
        evhttp_send_reply(request, 204, NULL, NULL);
    } else {
        evhttp_send_error(request, 404, NULL);
    }
}

static void destroy(struct live_server *server)
{
    while (!LIST_EMPTY(&server->subscriptions)) {
        struct subscription *subscription = LIST_FIRST(&server->subscriptions);
        struct evhttp_request *request = subscription->request;
        struct evhttp_connection *connection = evhttp_request_get_connection(request);
        if (connection) {
            evhttp_connection_set_closecb(connection, NULL, NULL);
            evhttp_connection_free(connection);
        }
        evhttp_request_free(request);
        LIST_REMOVE(subscription, link);
        free(subscription);
    }
    while (!LIST_EMPTY(&server->transfers)) {
        struct transfer *transfer = LIST_FIRST(&server->transfers);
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
    curl_global_cleanup();
    if (server->pipe[0] >= 0)
        close(server->pipe[0]);
    if (server->pipe[1] >= 0)
        close(server->pipe[1]);
    free(server->origin);
    free(server->upstream);
    free(server);
}

static void *serve(void *argument)
{
    struct live_server *server = argument;
    event_base_dispatch(server->loop);
    return NULL;
}

struct live_server *live_start(const char *upstream, unsigned port)
{
    struct live_server *server = calloc(1, sizeof *server);
    if (!server)
        return NULL;
    server->pipe[0] = server->pipe[1] = -1;
    atomic_init(&server->pending, RELOAD_NONE);
    uint32_t random;
    if (getrandom(&random, sizeof random, GRND_NONBLOCK) != sizeof random)
        random = (uint32_t)time(NULL);
    server->revision = ((uint64_t)random << 24) | 1;
    server->last_hard = server->revision;
    server->upstream = strdup(upstream);
    const char *path = strchr(strstr(upstream, "://") + 3, '/');
    server->origin = path ? strndup(upstream, (size_t)(path - upstream)) : strdup(upstream);
    server->port = port;
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK || !server->origin || !server->upstream ||
        pipe2(server->pipe, O_NONBLOCK | O_CLOEXEC) < 0)
        goto error;
    server->multi = curl_multi_init();
    server->loop = event_base_new();
    if (!server->multi || !server->loop)
        goto error;
    server->http = evhttp_new(server->loop);
    server->wake = event_new(server->loop, server->pipe[0], EV_READ | EV_PERSIST, wake_up, server);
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
    const struct timeval interval = {.tv_sec = 15};
    if (event_add(server->wake, NULL) < 0 || event_add(server->heartbeat, &interval) < 0 ||
        pthread_create(&server->thread, NULL, serve, server) != 0)
        goto error;
    printf("Live reload: http://localhost:%u → %s\n", port, upstream);
    return server;

error:
    destroy(server);
    return NULL;
}

void live_notify(struct live_server *server, enum reload_kind kind)
{
    int pending = atomic_load(&server->pending), requested = kind;
    while (pending < requested && !atomic_compare_exchange_weak(&server->pending, &pending, requested))
        ;
    ssize_t written = write(server->pipe[1], "!", 1);
    (void)written;
}

void live_stop(struct live_server *server)
{
    if (!server)
        return;
    close(server->pipe[1]);
    server->pipe[1] = -1;
    pthread_join(server->thread, NULL);
    destroy(server);
}
