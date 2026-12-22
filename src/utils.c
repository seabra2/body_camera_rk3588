#include "utils.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* 去掉首尾空白，返回新的开头 */
static char *trim(char *text)
{
    char *end = NULL;

    while (isspace((unsigned char)*text)) {
        text++;
    }
    end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1])) {
        end--;
    }
    *end = '\0';
    return text;
}

static int parse_integer(const char *text, long long min, long long max, long long *value)
{
    char *end = NULL;

    errno = 0;
    *value = strtoll(text, &end, 10);
    return (errno != 0 || end == text || *end != '\0' || *value < min || *value > max) ? -1 : 0;
}

static int parse_bool(const char *text, int *value)
{
    static const char *const names[][2] = {{"0", "1"}, {"false", "true"}, {"no", "yes"}, {"off", "on"}};

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        for (int j = 0; j < 2; ++j) {
            if (strcasecmp(text, names[i][j]) == 0) {
                *value = j;
                return 0;
            }
        }
    }
    return -1;
}

/* 返回 NULL 表示成功，否则返回出错原因 */
static const char *set_field(const UtilsConfigField *field, const char *text)
{
    long long number = 0;

    switch (field->type) {
    case UTILS_CONFIG_STRING:
        if (strlen(text) >= field->size) {
            return "value is too long";
        }
        strcpy(field->target, text);
        return NULL;
    case UTILS_CONFIG_UINT:
        if (parse_integer(text, 0, UINT32_MAX, &number) != 0) {
            return "expected a non-negative integer";
        }
        *(uint32_t *)field->target = (uint32_t)number;
        return NULL;
    case UTILS_CONFIG_INT:
        if (parse_integer(text, INT_MIN, INT_MAX, &number) != 0) {
            return "expected an integer";
        }
        *(int *)field->target = (int)number;
        return NULL;
    case UTILS_CONFIG_BOOL:
        return parse_bool(text, field->target) == 0 ? NULL : "expected 0 or 1";
    }
    return "unknown field type";
}

/* 处理一行，返回值同 set_field */
static const char *load_line(char *line, const char *path, int number, const UtilsConfigField *fields, size_t count)
{
    char *comment = strchr(line, '#');
    char *equal = NULL;
    const char *key = NULL;
    const char *value = NULL;

    if (comment) {
        *comment = '\0';
    }
    line = trim(line);
    if (line[0] == '\0') {
        return NULL;
    }
    equal = strchr(line, '=');
    if (!equal) {
        return "expected KEY=VALUE";
    }
    *equal = '\0';
    key = trim(line);
    value = trim(equal + 1);

    for (size_t i = 0; i < count; ++i) {
        if (strcmp(fields[i].key, key) == 0) {
            return value[0] ? set_field(&fields[i], value) : NULL;
        }
    }
    fprintf(stderr, "%s:%d: warning: unknown key %s\n", path, number, key);
    return NULL;
}

int utils_load_config(const char *path, const UtilsConfigField *fields, size_t count)
{
    const char *error = NULL;
    char line[512];
    int number = 0;
    FILE *file = fopen(path, "r");

    if (!file) {
        fprintf(stderr, "%s: %s\n", path, strerror(errno));
        return -1;
    }
    while (!error && fgets(line, sizeof(line), file)) {
        ++number;
        /* 一行没有读完整时不能当成两行处理 */
        error = strchr(line, '\n') || feof(file) ? load_line(line, path, number, fields, count) : "line is too long";
    }
    if (!error && ferror(file)) {
        error = "read error";
    }
    fclose(file);
    if (error) {
        fprintf(stderr, "%s:%d: %s\n", path, number, error);
        errno = EINVAL;
        return -1;
    }
    return 0;
}

int utils_mkdir_p(const char *path)
{
    char current[PATH_MAX];

    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    if (strlen(path) >= sizeof(current)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(current, path);

    /* 逐级创建：在每个 / 处截断一次，最后创建完整路径 */
    for (char *slash = strchr(current + 1, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash = '\0';
        if (mkdir(current, 0755) != 0 && errno != EEXIST) {
            return -1;
        }
        *slash = '/';
    }
    return mkdir(current, 0755) != 0 && errno != EEXIST ? -1 : 0;
}

void utils_sleep_ms(unsigned int ms)
{
    usleep(ms * 1000U);
}
