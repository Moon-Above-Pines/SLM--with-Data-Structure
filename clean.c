/*
 * clean.c —— 把任意 UTF-8 纯文本清洗成字符级语言模型语料 corpus.txt
 *
 * 编译（VS Code + MinGW gcc）：
 *     gcc -std=c99 -Wall -Wextra -O2 clean.c -o clean
 *
 * 运行：
 *     clean.exe 输入文件.txt
 *
 * 清洗规则：
 *   1. 保留 3 字节汉字（UTF-8 首字节为 0xE0~0xEF 的 CJK 汉字），
 *      并把中文逗号“，”（U+FF0C）也保留为普通字符；
 *   2. ASCII 字母、数字、标点、空格、换行全部丢弃；
 *   3. “。”“！”“？”作为句子结束符，输出换行；
 *   4. 中文逗号“，”保留；顿号“、”直接丢弃；
 *   5. 其他非汉字符号（中文引号、书名号、全角符号等）也丢弃；
 *   6. 文件开头的 UTF-8 BOM 会被跳过，不会混进语料。
 *
 * 输出文件固定为当前目录下的 corpus.txt。
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OUTPUT_FILE "corpus.txt"

/* 字符分类结果 */
enum character_kind {
    CHAR_DROP = 0,       /* 丢弃 */
    CHAR_KEEP = 1,       /* 保留为语料字符 */
    CHAR_SENTENCE_END = 2 /* 句子结束，输出换行 */
};

/*
 * 判断码点是否属于本程序要保留的 3 字节汉字。
 * 只取 CJK 扩展 A 区、基本区、兼容汉字区，避免把全角符号、
 * 中文引号等非汉字也当成语料字符。
 */
static int is_chinese_char(unsigned long cp)
{
    return (cp >= 0x3400UL && cp <= 0x4DBFUL) || /* CJK 扩展 A */
           (cp >= 0x4E00UL && cp <= 0x9FFFUL) || /* CJK 基本区 */
           (cp >= 0xF900UL && cp <= 0xFAFFUL);   /* CJK 兼容汉字 */
}

/* 中文句子结束标点：。！？ */
static int is_sentence_end(unsigned long cp)
{
    return cp == 0x3002UL || cp == 0xFF01UL || cp == 0xFF1FUL;
}

/* 顿号：、 */
static int is_dunhao(unsigned long cp)
{
    return cp == 0x3001UL;
}

/* 把“解码后的字符”归为保留、句子结束或丢弃三类 */
static int classify_character(unsigned long cp)
{
    if (is_sentence_end(cp)) {
        return CHAR_SENTENCE_END;
    }
    if (is_dunhao(cp)) {
        return CHAR_DROP; /* 顿号直接丢弃 */
    }
    if (is_chinese_char(cp) || cp == 0xFF0CUL) {
        return CHAR_KEEP;
    }
    return CHAR_DROP; /* ASCII、其他汉字区外字符、全角符号等全部丢弃 */
}

/*
 * 从 buf[*pos] 开始解码一个 UTF-8 字符。
 * 成功：返回 Unicode 码点，并把 *pos 移到该字符之后。
 * 失败：当前位置只前进 1 个字节，返回 -1，这样后面的合法字符还能继续处理。
 */
static long decode_utf8(const unsigned char *buf, size_t len, size_t *pos)
{
    unsigned char b0;
    unsigned long cp;
    unsigned long min_cp;
    size_t need;
    size_t i;

    if (*pos >= len) {
        return -1;
    }

    b0 = buf[*pos];

    /* ASCII：1 字节 */
    if ((b0 & 0x80u) == 0) {
        (*pos)++;
        return (long)b0;
    }

    /* 根据首字节确定 UTF-8 序列长度和初始码点 */
    if ((b0 & 0xE0u) == 0xC0u) {
        need = 2;
        cp = (unsigned long)(b0 & 0x1Fu);
        min_cp = 0x80UL;
    } else if ((b0 & 0xF0u) == 0xE0u) {
        need = 3;
        cp = (unsigned long)(b0 & 0x0Fu);
        min_cp = 0x800UL;
    } else if ((b0 & 0xF8u) == 0xF0u) {
        need = 4;
        cp = (unsigned long)(b0 & 0x07u);
        min_cp = 0x10000UL;
    } else {
        (*pos)++;
        return -1; /* 非法首字节 */
    }

    if (len - *pos < need) {
        (*pos)++;
        return -1; /* 序列不完整 */
    }

    for (i = 1; i < need; i++) {
        unsigned char bi = buf[*pos + i];

        if ((bi & 0xC0u) != 0x80u) {
            (*pos)++;
            return -1; /* 后续字节不是 10xxxxxx */
        }
        cp = (cp << 6) | (unsigned long)(bi & 0x3Fu);
    }

    /* 排除过长编码、代理码点以及超出 Unicode 范围的码点 */
    if (cp < min_cp || cp > 0x10FFFFUL ||
        (cp >= 0xD800UL && cp <= 0xDFFFUL)) {
        (*pos)++;
        return -1;
    }

    *pos += need;
    return (long)cp;
}

/* 返回文件开头 UTF-8 BOM 的字节数；没有 BOM 时返回 0 */
static size_t skip_utf8_bom(const unsigned char *buf, size_t len)
{
    if (len >= 3 &&
        buf[0] == 0xEFu && buf[1] == 0xBBu && buf[2] == 0xBFu) {
        return 3;
    }
    return 0;
}

/*
 * 把整个文件读入动态缓冲区。
 * 这样可以先统计原文，再写输出文件，不需要第二次打开输入文件。
 */
static unsigned char *read_entire_file(const char *path, size_t *out_len)
{
    FILE *fp;
    unsigned char *buffer;
    size_t capacity = 8192;
    size_t length = 0;

    fp = fopen(path, "rb");
    if (fp == NULL) {
        fprintf(stderr, "Cannot open input file \"%s\": %s\n",
                path, strerror(errno));
        return NULL;
    }

    buffer = (unsigned char *)malloc(capacity);
    if (buffer == NULL) {
        fprintf(stderr, "Out of memory while reading \"%s\".\n", path);
        fclose(fp);
        return NULL;
    }

    for (;;) {
        size_t got;

        if (length == capacity) {
            size_t new_capacity;
            unsigned char *grown;

            if (capacity > (size_t)-1 / 2) {
                fprintf(stderr, "Input file \"%s\" is too large.\n", path);
                free(buffer);
                fclose(fp);
                return NULL;
            }

            new_capacity = capacity * 2;
            grown = (unsigned char *)realloc(buffer, new_capacity);
            if (grown == NULL) {
                fprintf(stderr, "Out of memory while reading \"%s\".\n", path);
                free(buffer);
                fclose(fp);
                return NULL;
            }
            buffer = grown;
            capacity = new_capacity;
        }

        got = fread(buffer + length, 1, capacity - length, fp);
        length += got;

        if (got == 0) {
            if (ferror(fp)) {
                fprintf(stderr, "Error while reading \"%s\": %s\n",
                        path, strerror(errno));
                free(buffer);
                fclose(fp);
                return NULL;
            }
            break; /* 正常读到文件末尾 */
        }
    }

    if (fclose(fp) != 0) {
        fprintf(stderr, "Error while closing \"%s\": %s\n",
                path, strerror(errno));
        free(buffer);
        return NULL;
    }

    *out_len = length;
    return buffer;
}

int main(int argc, char *argv[])
{
    const char *input_path;
    unsigned char *buffer;
    size_t length;
    size_t start;
    size_t pos;
    size_t input_chars = 0;
    size_t input_sentences = 0;
    size_t corpus_chars = 0;
    size_t corpus_sentences = 0;
    int has_content = 0;
    FILE *out;
    int write_failed = 0;

    if (argc != 2) {
        fprintf(stderr, "Usage: %s <input-file>\n",
                (argc > 0) ? argv[0] : "clean");
        return 1;
    }
    input_path = argv[1];

    buffer = read_entire_file(input_path, &length);
    if (buffer == NULL) {
        return 1;
    }

    start = skip_utf8_bom(buffer, length);

    /*
     * 第一遍：统计原文的字符总数和句子数。
     * “句子”按“至少包含一个保留汉字、且以。！？结束”的片段计数；
     * 文末没有结束符但仍有汉字的片段也算一句。
     */
    pos = start;
    while (pos < length) {
        long decoded = decode_utf8(buffer, length, &pos);
        unsigned long cp;
        int kind;

        if (decoded < 0) {
            continue; /* 跳过非法 UTF-8 字节 */
        }
        cp = (unsigned long)decoded;

        if (cp == 0xFEFFUL) {
            continue; /* 跳过正文中偶发的 BOM/零宽字符 */
        }

        input_chars++;
        kind = classify_character(cp);

        if (kind == CHAR_SENTENCE_END) {
            if (has_content) {
                input_sentences++;
                has_content = 0;
            }
        } else if (kind == CHAR_KEEP) {
            has_content = 1;
        }
    }
    if (has_content) {
        input_sentences++;
    }

    printf("Before: total characters = %zu, sentences = %zu\n",
           input_chars, input_sentences);

    out = fopen(OUTPUT_FILE, "wb");
    if (out == NULL) {
        fprintf(stderr, "Cannot create output file \"%s\": %s\n",
                OUTPUT_FILE, strerror(errno));
        free(buffer);
        return 1;
    }

    /*
     * 第二遍：写 corpus.txt。
     * 每个保留的汉字原样写入（3 字节 UTF-8），句末标点换成换行。
     * 连续出现多个。！？时不会产生空行；每句占一行。
     */
    pos = start;
    has_content = 0;
    while (pos < length) {
        size_t char_start = pos;
        long decoded = decode_utf8(buffer, length, &pos);
        unsigned long cp;
        int kind;

        if (decoded < 0) {
            continue;
        }
        cp = (unsigned long)decoded;

        if (cp == 0xFEFFUL) {
            continue;
        }

        kind = classify_character(cp);

        if (kind == CHAR_SENTENCE_END) {
            if (has_content) {
                if (fputc('\n', out) == EOF) {
                    write_failed = 1;
                    break;
                }
                corpus_sentences++;
                has_content = 0;
            }
        } else if (kind == CHAR_KEEP) {
            size_t bytes = pos - char_start;

            if (fwrite(buffer + char_start, 1, bytes, out) != bytes) {
                write_failed = 1;
                break;
            }
            corpus_chars++;
            has_content = 1;
        }
    }

    /* 文末最后一句没有结束符时，补一个换行，保证每句占一行 */
    if (!write_failed && has_content) {
        if (fputc('\n', out) == EOF) {
            write_failed = 1;
        } else {
            corpus_sentences++;
        }
    }

    if (ferror(out)) {
        write_failed = 1;
    }
    if (fclose(out) != 0) {
        write_failed = 1;
    }

    if (write_failed) {
        fprintf(stderr, "Error while writing \"%s\".\n", OUTPUT_FILE);
        free(buffer);
        return 1;
    }

    printf("After : characters in %s = %zu, sentences = %zu\n",
           OUTPUT_FILE, corpus_chars, corpus_sentences);

    free(buffer);
    return 0;
}
