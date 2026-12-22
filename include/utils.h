#ifndef RECORD_DEVICE_APP_UTILS_H
#define RECORD_DEVICE_APP_UTILS_H

#include <stddef.h>

typedef enum UtilsConfigType {
    UTILS_CONFIG_STRING, /* char[]，size 是数组大小 */
    UTILS_CONFIG_UINT,   /* uint32_t */
    UTILS_CONFIG_INT,    /* int */
    UTILS_CONFIG_BOOL,   /* int，取值 0 或 1；接受 1/0、true/false、yes/no、on/off */
} UtilsConfigType;

/* 配置文件中的一项和它要写入的变量 */
typedef struct UtilsConfigField {
    const char *key;
    UtilsConfigType type;
    void *target;
    size_t size;
} UtilsConfigField;

#define UTILS_CONFIG_FIELD(key, type, variable) { key, type, &(variable), sizeof(variable) }

/*
 * 读取 KEY=VALUE 格式的配置文件，# 之后是注释。
 * 文件里没有写或值为空的项保持原值，所以调用前先填好默认值；同一项写了多次时以最后一次为准。
 * 值不合法时打印文件名、行号和原因并返回 -1；不认识的项只打印警告。
 */
int utils_load_config(const char *path, const UtilsConfigField *fields, size_t count);

int utils_mkdir_p(const char *path);
void utils_sleep_ms(unsigned int ms);

#endif
