#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "graph.h"

#define DEFAULT_SEED 1u

/* 图中允许的字符：U+4E00~U+9FFF 汉字，以及中文逗号 U+FF0C */
static int is_supported_codepoint(unsigned long cp)
{
    return (cp >= CJK_FIRST && cp <= CJK_LAST) ||
           cp == COMMA_CODEPOINT;
}

static void print_usage(const char *program)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s [corpus-file]\n"
            "  %s [corpus-file] --show U+XXXX ...\n"
            "  %s [corpus-file] generate <start> <count> <max-len> [-v] [--seed N] [--temp alpha]\n"
            "  %s [corpus-file] best <start> <end>\n",
            program, program, program, program);
}

/*
 * 解析十六进制码点，例如 4F60、0x4F60 或 U+4F60。
 */
static int parse_hex_codepoint(const char *text, unsigned long *out_cp)
{
    char *end = NULL;
    unsigned long value;

    if ((text[0] == 'U' || text[0] == 'u') && text[1] == '+') {
        text += 2;
    }

    errno = 0;
    value = strtoul(text, &end, 16);
    if (text == end || *end != '\0' || errno != 0) {
        return 0;
    }
    if (!is_supported_codepoint(value)) {
        return 0;
    }

    *out_cp = value;
    return 1;
}

/*
 * 解析一个 UTF-8 编码的 3 字节汉字或中文逗号。
 */
static int parse_utf8_graph_char(const char *text, unsigned long *out_cp)
{
    const unsigned char *s = (const unsigned char *)text;
    unsigned long cp;

    if (strlen(text) != 3u ||
        s[0] < 0xE0u || s[0] > 0xEFu ||
        (s[1] & 0xC0u) != 0x80u ||
        (s[2] & 0xC0u) != 0x80u) {
        return 0;
    }

    cp = ((unsigned long)(s[0] & 0x0Fu) << 12) |
         ((unsigned long)(s[1] & 0x3Fu) << 6) |
         (unsigned long)(s[2] & 0x3Fu);

    if (!is_supported_codepoint(cp)) {
        return 0;
    }

    *out_cp = cp;
    return 1;
}

#ifdef _WIN32
/*
 * Windows 下 main() 的 argv 使用系统 ANSI 代码页（中文系统通常是 GBK）。
 * 这里再尝试一次 ACP 到 Unicode 的转换，方便直接写：
 *     graph.exe generate 你 5 30 -v
 */
static int parse_ansi_graph_char(const char *text, unsigned long *out_cp)
{
    wchar_t wide[4];
    int count;

    count = MultiByteToWideChar(CP_ACP, 0, text, -1, wide, 4);
    if (count == 2 &&
        is_supported_codepoint((unsigned long)wide[0])) {
        *out_cp = (unsigned long)wide[0];
        return 1;
    }
    return 0;
}
#endif

/*
 * 起始字符支持三种写法：
 *   1. 十六进制码点：4F60、0x4F60、U+4F60；
 *   2. UTF-8 的一个汉字或中文逗号；
 *   3. Windows 下命令行传入的 ANSI/GBK 编码汉字或逗号。
 */
static int parse_start_codepoint(const char *text, unsigned long *out_cp)
{
    if (parse_hex_codepoint(text, out_cp)) {
        return 1;
    }
    if (parse_utf8_graph_char(text, out_cp)) {
        return 1;
    }
#ifdef _WIN32
    if (parse_ansi_graph_char(text, out_cp)) {
        return 1;
    }
#endif
    return 0;
}

/* 解析正整数（句数、最大长度） */
static int parse_positive_int(const char *text, int *out_value)
{
    char *end = NULL;
    long value;

    errno = 0;
    value = strtol(text, &end, 10);
    if (text == end || *end != '\0' || errno != 0) {
        return 0;
    }
    if (value <= 0 || value > INT_MAX) {
        return 0;
    }

    *out_value = (int)value;
    return 1;
}

/* 解析正实数（温度 alpha） */
static int parse_positive_double(const char *text, double *out_value)
{
    char *end = NULL;
    double value;

    errno = 0;
    value = strtod(text, &end);
    if (text == end || *end != '\0' || errno != 0) {
        return 0;
    }
    if (!(value > 0.0) || !isfinite(value)) {
        return 0;
    }

    *out_value = value;
    return 1;
}

/* 解析 rand()/srand() 使用的无符号种子 */
static int parse_seed(const char *text, unsigned int *out_seed)
{
    char *end = NULL;
    unsigned long value;

    if (text[0] < '0' || text[0] > '9') {
        return 0;
    }

    errno = 0;
    value = strtoul(text, &end, 10);
    if (text == end || *end != '\0' || errno != 0) {
        return 0;
    }
    if (value > UINT_MAX) {
        return 0;
    }

    *out_seed = (unsigned int)value;
    return 1;
}

int main(int argc, char *argv[])
{
    const char *program = (argc > 0) ? argv[0] : "graph";
    const char *corpus_path = "corpus.txt";
    int argi = 1;
    int mode = 0; /* 0=统计，1=--show，2=generate，3=best/path */
    unsigned long start_cp = 0;
    int sentence_count = 0;
    int max_len = 0;
    unsigned int seed = DEFAULT_SEED;
    double temperature = 1.0;
    int verbose = 0;
    int i;
    unsigned long end_cp = 0;
    int exit_code = 0;

#ifdef _WIN32
    /*
     * 本程序会打印汉字。将控制台输出代码页设为 UTF-8，
     * 避免 Windows 默认代码页导致汉字乱码。
     */
    (void)SetConsoleOutputCP(CP_UTF8);
#endif

    if (argc > 1 &&
        (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        print_usage(program);
        return 0;
    }

    /*
     * 用法：
     *   graph.exe
     *   graph.exe 语料文件
     *   graph.exe [语料文件] --show U+4F60 ...
     *   graph.exe [语料文件] generate 你 5 30 -v --seed 123
     *   graph.exe [语料文件] best 你 界
     *
     * 第一个参数不是 generate / --show / best / path 时，
     * 把它当作语料文件名。
     */
    if (argc > 1 &&
        strcmp(argv[1], "generate") != 0 &&
        strcmp(argv[1], "--show") != 0 &&
        strcmp(argv[1], "best") != 0 &&
        strcmp(argv[1], "path") != 0) {
        corpus_path = argv[1];
        argi = 2;
    }

    if (argi < argc) {
        if (strcmp(argv[argi], "--show") == 0) {
            mode = 1;
            argi++;
            if (argi >= argc) {
                fprintf(stderr, "No codepoint specified after --show.\n");
                return 1;
            }
        } else if (strcmp(argv[argi], "generate") == 0) {
            mode = 2;
            argi++;
        } else if (strcmp(argv[argi], "best") == 0 ||
                   strcmp(argv[argi], "path") == 0) {
            mode = 3;
            argi++;
        } else {
            print_usage(program);
            return 1;
        }
    }

    if (mode == 2) {
        if (argi + 2 >= argc) {
            fprintf(stderr, "generate needs: <start> <count> <max-len>\n");
            print_usage(program);
            return 1;
        }

        if (!parse_start_codepoint(argv[argi], &start_cp)) {
            fprintf(stderr,
                    "Invalid start character/codepoint \"%s\"; use a Chinese character, comma, or hex U+XXXX.\n",
                    argv[argi]);
            return 1;
        }
        if (!parse_positive_int(argv[argi + 1], &sentence_count)) {
            fprintf(stderr, "Invalid sentence count \"%s\".\n", argv[argi + 1]);
            return 1;
        }
        if (!parse_positive_int(argv[argi + 2], &max_len)) {
            fprintf(stderr, "Invalid max length \"%s\".\n", argv[argi + 2]);
            return 1;
        }
        argi += 3;

        /* 剩余选项：-v / --verbose、--seed N / -s N / --seed=N、--temp alpha / -t alpha / --temp=alpha */
        while (argi < argc) {
            const char *option = argv[argi];

            if (strcmp(option, "-v") == 0 ||
                strcmp(option, "--verbose") == 0) {
                verbose = 1;
                argi++;
            } else if (strcmp(option, "--seed") == 0 ||
                       strcmp(option, "-s") == 0) {
                if (argi + 1 >= argc) {
                    fprintf(stderr, "Missing seed value after %s.\n", option);
                    return 1;
                }
                if (!parse_seed(argv[argi + 1], &seed)) {
                    fprintf(stderr, "Invalid seed \"%s\".\n", argv[argi + 1]);
                    return 1;
                }
                argi += 2;
            } else if (strncmp(option, "--seed=", 7) == 0) {
                if (!parse_seed(option + 7, &seed)) {
                    fprintf(stderr, "Invalid seed \"%s\".\n", option + 7);
                    return 1;
                }
                argi++;
            } else if (strcmp(option, "--temp") == 0 ||
                       strcmp(option, "-t") == 0) {
                if (argi + 1 >= argc) {
                    fprintf(stderr, "Missing temperature after %s.\n", option);
                    return 1;
                }
                if (!parse_positive_double(argv[argi + 1], &temperature)) {
                    fprintf(stderr, "Invalid temperature \"%s\".\n",
                            argv[argi + 1]);
                    return 1;
                }
                argi += 2;
            } else if (strncmp(option, "--temp=", 7) == 0) {
                if (!parse_positive_double(option + 7, &temperature)) {
                    fprintf(stderr, "Invalid temperature \"%s\".\n",
                            option + 7);
                    return 1;
                }
                argi++;
            } else {
                fprintf(stderr, "Unknown option \"%s\".\n", option);
                print_usage(program);
                return 1;
            }
        }
    }

    if (mode == 3) {
        if (argi + 1 >= argc) {
            fprintf(stderr, "best needs: <start> <end>\n");
            print_usage(program);
            return 1;
        }
        if (!parse_start_codepoint(argv[argi], &start_cp)) {
            fprintf(stderr,
                    "Invalid start character/codepoint \"%s\"; use a Chinese character, comma, or hex U+XXXX.\n",
                    argv[argi]);
            return 1;
        }
        if (!parse_start_codepoint(argv[argi + 1], &end_cp)) {
            fprintf(stderr,
                    "Invalid end character/codepoint \"%s\"; use a Chinese character, comma, or hex U+XXXX.\n",
                    argv[argi + 1]);
            return 1;
        }
        argi += 2;
        if (argi != argc) {
            fprintf(stderr, "Unexpected extra argument \"%s\".\n", argv[argi]);
            return 1;
        }
    }

    if (!graph_build_from_corpus(corpus_path)) {
        return 1;
    }

    if (mode == 0) {
        graph_print_stats();
    } else if (mode == 1) {
        graph_print_stats();

        for (i = argi; i < argc; i++) {
            unsigned long cp;
            int vertex_index;

            if (!parse_start_codepoint(argv[i], &cp)) {
                fprintf(stderr,
                        "Invalid character/codepoint \"%s\"; use a Chinese character, comma, or hex U+XXXX.\n",
                        argv[i]);
                graph_free();
                return 1;
            }
            vertex_index = (cp == COMMA_CODEPOINT)
                               ? COMMA_INDEX
                               : (int)(cp - CJK_FIRST);
            graph_print_vertex_probabilities(vertex_index);
        }
    } else if (mode == 2) {
        if (!graph_contains_codepoint(start_cp)) {
            fprintf(stderr,
                    "Start character U+%04lX is not in the graph.\n",
                    start_cp);
            graph_free();
            return 1;
        }

        graph_apply_temperature(temperature);

        /*
         * 只在这里播种一次，之后所有句子共用同一条 rand() 序列。
         * 不要在每句开始时重新 srand，否则每句都会重复同样的随机序列。
         */
        srand(seed);
        fprintf(stderr, "Temperature: %.6g\n", temperature);
        fprintf(stderr, "Seed: %u\n", seed);

        graph_set_generation_verbose(verbose);

        for (i = 0; i < sentence_count; i++) {
            generate((int)start_cp, max_len);
        }
    } else {
        if (!graph_print_most_likely_path((int)start_cp, (int)end_cp)) {
            exit_code = 1;
        }
    }

    graph_free();
    return exit_code;
}
