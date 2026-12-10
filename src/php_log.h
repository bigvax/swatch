#ifndef SWATCH_PHP_LOG_H
#define SWATCH_PHP_LOG_H

#include <ctype.h>
#include <string.h>

enum php_log_level { PHP_LOG_UNKNOWN, PHP_LOG_INFO, PHP_LOG_NOTICE, PHP_LOG_WARNING, PHP_LOG_ERROR };

static inline int php_log_prefix(const char *text, const char *prefix)
{
    while (*prefix && tolower((unsigned char)*text) == tolower((unsigned char)*prefix)) {
        ++text;
        ++prefix;
    }
    return !*prefix;
}

static inline const char *nginx_log_level(const char *line)
{
    if (strlen(line) < 22 || line[4] != '/' || line[7] != '/' || line[10] != ' ' ||
        line[13] != ':' || line[16] != ':' || line[19] != ' ' || line[20] != '[')
        return NULL;
    return line + 21;
}

static inline enum php_log_level php_message_level(const char *message)
{
    if (php_log_prefix(message, "Fatal error:") || php_log_prefix(message, "Parse error:") ||
        php_log_prefix(message, "Recoverable fatal error:") || php_log_prefix(message, "Error:") ||
        php_log_prefix(message, "User error:"))
        return PHP_LOG_ERROR;
    if (php_log_prefix(message, "Warning:") || php_log_prefix(message, "Deprecated:"))
        return PHP_LOG_WARNING;
    if (php_log_prefix(message, "Notice:") || php_log_prefix(message, "Strict Standards:"))
        return PHP_LOG_NOTICE;
    return PHP_LOG_UNKNOWN;
}

static inline enum php_log_level php_log_severity(const char *line)
{
    const char *nginx = nginx_log_level(line);
    if (nginx) {
        enum php_log_level level = PHP_LOG_UNKNOWN;
        for (const char *part = line; (part = strstr(part, "PHP message: PHP ")) != NULL;) {
            part += strlen("PHP message: PHP ");
            enum php_log_level current = php_message_level(part);
            if (current > level)
                level = current;
        }
        if (level != PHP_LOG_UNKNOWN)
            return level;
        if (php_log_prefix(nginx, "error]") || php_log_prefix(nginx, "crit]") ||
            php_log_prefix(nginx, "alert]") || php_log_prefix(nginx, "emerg]"))
            return PHP_LOG_ERROR;
        if (php_log_prefix(nginx, "warn]"))
            return PHP_LOG_WARNING;
        if (php_log_prefix(nginx, "notice]"))
            return PHP_LOG_NOTICE;
        return PHP_LOG_INFO;
    }
    if (*line == '[') {
        const char *end = strchr(line, ']');
        if (end)
            line = end + 1;
    }
    while (isspace((unsigned char)*line))
        ++line;
    return php_message_level(php_log_prefix(line, "PHP ") ? line + 4 : line);
}

#endif
