// Internal helpers for the Live Reload server, included only by live.c.
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#endif

static const char *site_type(const char *name)
{
    static const struct { const char *ext, *mime; } types[] = {
        {"html","text/html; charset=utf-8"}, {"htm","text/html; charset=utf-8"},
        {"css","text/css; charset=utf-8"}, {"js","text/javascript; charset=utf-8"},
        {"mjs","text/javascript; charset=utf-8"}, {"json","application/json"},
        {"webmanifest","application/manifest+json"}, {"wasm","application/wasm"},
        {"txt","text/plain; charset=utf-8"}, {"xml","application/xml"},
        {"png","image/png"}, {"gif","image/gif"}, {"svg","image/svg+xml"},
        {"jpg","image/jpeg"}, {"jpeg","image/jpeg"}, {"webp","image/webp"},
        {"avif","image/avif"}, {"ico","image/x-icon"}, {"woff","font/woff"},
        {"woff2","font/woff2"}, {"ttf","font/ttf"}, {"otf","font/otf"},
        {"mp4","video/mp4"}, {"webm","video/webm"}, {"mp3","audio/mpeg"},
        {"ogg","audio/ogg"}, {"wav","audio/wav"}, {"pdf","application/pdf"}
    };
    const char *dot = strrchr(name, '.');
    if (dot && g_ascii_strcasecmp(name, "swatch.json") && g_ascii_strcasecmp(name, "projects.json"))
        for (size_t i = 0; i < G_N_ELEMENTS(types); i++)
            if (!g_ascii_strcasecmp(dot + 1, types[i].ext))
                return types[i].mime;
    return NULL;
}

#ifdef _WIN32
static wchar_t *site_final(HANDLE h)
{
    DWORD n = GetFinalPathNameByHandleW(h, NULL, 0, 0);
    if (!n) return NULL;
    wchar_t *path = g_new(wchar_t, n);
    DWORD used = GetFinalPathNameByHandleW(h, path, n, 0);
    if (used && used < n) return path;
    g_free(path);
    return NULL;
}
#endif

// Check the opened object itself so a renamed path cannot redirect a read.
static int site_open(const char *root, char **parts, bool *directory, gint64 *length)
{
#ifdef _WIN32
    g_autofree char *relative = g_strjoinv("\\", parts);
    g_autofree char *path = g_build_filename(root, relative, NULL);
    g_autofree gunichar2 *base = g_utf8_to_utf16(root,-1,NULL,NULL,NULL);
    g_autofree gunichar2 *file = g_utf8_to_utf16(path,-1,NULL,NULL,NULL);
    if (!base || !file) return -1;
    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE parent = CreateFileW((LPCWSTR)base, FILE_READ_ATTRIBUTES, share, NULL,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (parent == INVALID_HANDLE_VALUE) return -1;
    g_autofree wchar_t *prefix = site_final(parent);
    CloseHandle(parent);
    if (!prefix) return -1;
    HANDLE h = CreateFileW((LPCWSTR)file, GENERIC_READ, share, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    g_autofree wchar_t *actual = site_final(h);
    size_t n = wcslen(prefix);
    BY_HANDLE_FILE_INFORMATION info;
    int fd = -1;
    const size_t skip = n + (n && prefix[n-1] != L'\\');
    if (actual && n && !wcsncmp(actual,prefix,n) &&
        (prefix[n-1] == L'\\' || actual[n] == L'\\') &&
        GetFileType(h) == FILE_TYPE_DISK && GetFileInformationByHandle(h,&info)) {
        *directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        *length = ((gint64)info.nFileSizeHigh << 32) | info.nFileSizeLow;
        if (!*directory && site_type(parts[g_strv_length(parts)-1])) {
            g_autofree gunichar2 *expected = g_utf8_to_utf16(relative,-1,NULL,NULL,NULL);
            if (expected && !_wcsicmp(actual + skip, (LPCWSTR)expected))
                fd = _open_osfhandle((intptr_t)h, _O_RDONLY | _O_BINARY);
        }
    }
    if (fd < 0) CloseHandle(h);
    return fd;
#else
    int fd = open(root, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    for (int i = 0; fd >= 0 && parts[i]; i++) {
        int next = openat(fd, parts[i], O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        close(fd);
        fd = next;
    }
    if (fd < 0) return -1;
    struct stat st;
    if (!fstat(fd, &st)) {
        *directory = S_ISDIR(st.st_mode);
        *length = st.st_size;
        if (S_ISREG(st.st_mode)) return fd;
    }
    close(fd);
    return -1;
#endif
}

// Store decoded, slash-delimited mount names without leading/trailing slashes.
static const char *read_routes(json_object *options, const char *base, GHashTable *map, bool remote, const char *project)
{
    json_object *entries = NULL;
    if (!json_object_object_get_ex(options, remote ? "proxyRoutes" : "staticRoutes", &entries))
        return NULL;
    if (!json_object_is_type(entries, json_type_object))
        return "Укажи разделы сайта в виде пар «путь → адрес или папка».";
    json_object_object_foreach(entries, key, value) {
        const char *start = key + (*key == '/');
        size_t n = strlen(start);
        if (n && start[n-1] == '/') n--;
        g_autofree char *prefix = g_strndup(start, n);
        if (!n || strpbrk(prefix, "%?#:\\\r\n") || !g_utf8_validate(prefix,-1,NULL) ||
            g_hash_table_contains(map, prefix))
            return "Укажи уникальный путь раздела, например /cluebook/.";
        g_auto(GStrv) segments = g_strsplit(prefix, "/", -1);
        for (int i = 0; segments[i]; i++)
            if (!*segments[i] || *segments[i] == '.' || !strcmp(segments[i], "__swatch"))
                return "В пути раздела нельзя использовать пустые, скрытые или служебные каталоги.";
        const char *dir = json_object_is_type(value, json_type_string) ? json_object_get_string(value) : NULL;
        if (!dir || !*dir || strlen(dir) != (size_t)json_object_get_string_len(value))
            return remote ? "Укажи адрес прокси для раздела." : "Укажи папку локального раздела.";
        if (remote) {
            struct evhttp_uri *url = evhttp_uri_parse(dir);
            const char *host = url ? evhttp_uri_get_host(url) : NULL;
            const char *path = url ? evhttp_uri_get_path(url) : NULL;
            int port = url ? evhttp_uri_get_port(url) : -1;
            bool valid = host && *host && (g_str_has_prefix(dir,"http://") || g_str_has_prefix(dir,"https://")) &&
                !evhttp_uri_get_userinfo(url) && !evhttp_uri_get_query(url) && !evhttp_uri_get_fragment(url) &&
                (!path || !*path || !strcmp(path,"/")) && port != 0 && port <= 65535;
            if (valid && (!strcasecmp(host,"localhost") || !strcmp(host,"127.0.0.1")) &&
                (port >= 0 ? port : (g_str_has_prefix(dir,"https://") ? 443 : 80)) ==
                    json_object_get_int(json_object_object_get(options,"port")))
                valid = false;
            if (url) evhttp_uri_free(url);
            if (!valid)
                return "Для прокси раздела укажи http:// или https:// и хост без пути. Не указывай сам Live Reload.";
            g_hash_table_insert(map, g_steal_pointer(&prefix), g_strndup(dir, strlen(dir) - g_str_has_suffix(dir, "/")));
            continue;
        }
        g_autofree char *folder = g_canonicalize_filename(dir, base);
        if (!folder || !g_file_test(folder, G_FILE_TEST_IS_DIR)) {
            // Keep the returned diagnostic valid until the next failure on this thread.
            static GPrivate diagnostic = G_PRIVATE_INIT(g_free);
            char *message = g_strdup_printf("Проект «%s». Не найдена папка раздела «%s»:\n%s",
                                           project, key, folder ? folder : dir);
            g_private_replace(&diagnostic, message);
            return message;
        }
        g_hash_table_insert(map, g_steal_pointer(&prefix), g_steal_pointer(&folder));
    }
    return NULL;
}

const char *live_routes(json_object *options, const char *base, GHashTable **routes, const char *project)
{
    *routes = NULL;
    g_autoptr(GHashTable) map = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    const char *error = read_routes(options, base, map, false, project);
    if (!error) error = read_routes(options, base, map, true, project);
    if (!error && g_hash_table_size(map)) *routes = g_steal_pointer(&map);
    return error;
}

static void site_redirect(struct evhttp_request *req, const char *uri, size_t size, const char *query)
{
    g_autofree char *location = g_strdup_printf("%.*s/%s",(int)size,uri,query ? query : "");
    evhttp_add_header(evhttp_request_get_output_headers(req),"Location",location);
    evhttp_send_reply(req,302,"Found",NULL);
}

static void site_reply(struct live_server *server, struct evhttp_request *req, const char *uri)
{
    struct evkeyvalq *headers = evhttp_request_get_output_headers(req);
    enum evhttp_cmd_type method = evhttp_request_get_command(req);
    if (!uri || *uri != '/' || uri[1] == '/' || strchr(uri,'\\')) {
        evhttp_send_error(req, 400, NULL);
        return;
    }
    const char *query = strchr(uri,'?');
    size_t size = query ? (size_t)(query-uri) : strlen(uri);
    g_autofree char *path = g_uri_unescape_segment(uri+1,uri+size,"/\\");
    const char *root = server->static_site ? server->upstream : NULL;
    const char *relative = path;
    size_t matched = 0;
    if (path && server->routes) {
        GHashTableIter it;
        gpointer key, folder;
        g_hash_table_iter_init(&it, server->routes);
        while (g_hash_table_iter_next(&it, &key, &folder)) {
            size_t n = strlen(key);
            if (n > matched && !strncmp(path, key, n) && (!path[n] || path[n] == '/')) {
                root = folder;
                matched = n;
            }
        }
    }
    if (path && (!root || (matched && !g_path_is_absolute(root)))) {
        proxy(server, req, uri, root);
        return;
    }
    if (method != EVHTTP_REQ_GET && method != EVHTTP_REQ_HEAD) {
        evhttp_add_header(headers, "Allow", "GET, HEAD");
        evhttp_send_error(req, 405, "Method Not Allowed");
        return;
    }
    if (!path || !g_utf8_validate(path,-1,NULL) || strpbrk(path,":\\\r\n")) {
        evhttp_send_error(req, 400, NULL);
        return;
    }
    if (matched) {
        if (!path[matched]) {
            site_redirect(req, uri, size, query);
            return;
        }
        relative = path + matched + 1;
    }
    bool index = uri[size-1] == '/';
    g_autofree char *target = g_strconcat(relative,index ? "index.html" : "",NULL);
    g_auto(GStrv) parts = g_strsplit(target,"/",-1);
    const char *name = NULL;
    for (int i = 0; parts[i]; i++) {
        name = parts[i];
#ifdef _WIN32
        // Do not open DOS devices supplied as URL components.
        size_t stem = strcspn(name, ". ");
        if ((stem == 3 && (!g_ascii_strncasecmp(name,"con",3) ||
                          !g_ascii_strncasecmp(name,"nul",3) ||
                          !g_ascii_strncasecmp(name,"prn",3) ||
                          !g_ascii_strncasecmp(name,"aux",3))) ||
            (stem == 4 && g_ascii_isdigit(name[3]) &&
             (!g_ascii_strncasecmp(name,"com",3) || !g_ascii_strncasecmp(name,"lpt",3)))) {
            evhttp_send_error(req, 404, NULL);
            return;
        }
#endif
        if (!*name || *name == '.' || g_str_has_suffix(name,".") || g_str_has_suffix(name," ") ||
            !g_ascii_strcasecmp(name,"node_modules")) {
            evhttp_send_error(req, 404, NULL);
            return;
        }
    }
    bool directory = false;
    gint64 length = 0;
    int fd = site_open(root,parts,&directory,&length);
    if (directory && !index) {
        site_redirect(req, uri, size, query);
        return;
    }
    const char *type = name ? site_type(name) : NULL;
    if (fd < 0 || !type || length > 64*1024*1024) {
        if (fd >= 0) close(fd);
        evhttp_send_error(req,type && length > 64*1024*1024 ? 413 : 404,NULL);
        return;
    }
    FILE *file = fdopen(fd,"rb");
    if (!file) { close(fd); evhttp_send_error(req,500,NULL); return; }
    struct evbuffer *body = evbuffer_new();
    char chunk[32768];
    gint64 left = length;
    while (body && left > 0) {
        size_t got = fread(chunk,1,(size_t)MIN(left,(gint64)sizeof chunk),file);
        if (!got || evbuffer_add(body,chunk,got)) break;
        left -= got;
    }
    fclose(file);
    if (!body || left) {
        if (body) evbuffer_free(body);
        evhttp_send_error(req,500,NULL);
        return;
    }
    if (g_str_has_prefix(type,"text/html")) {
        struct transfer page = {.body=body,.revision=server->revision};
        struct evbuffer *edited = inject_script(&page);
        if (edited) { evbuffer_free(body); body = edited; }
    }
    evhttp_add_header(headers,"Content-Type",type);
    evhttp_add_header(headers,"Cache-Control","no-store");
    evhttp_add_header(headers,"X-Content-Type-Options","nosniff");
    char count[32];
    snprintf(count,sizeof count,"%zu",evbuffer_get_length(body));
    evhttp_add_header(headers,"Content-Length",count);
    evhttp_send_reply(req,200,"OK",method == EVHTTP_REQ_HEAD ? NULL : body);
    evbuffer_free(body);
}
