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
#define MAX_PREFIX_CHARS 256
#define MENU_DEFAULT_MAX_LEN 30
#define MENU_DEFAULT_TEMPERATURE 1.0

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
            "  %s [corpus-file]              (interactive menu)\n"
            "  %s [corpus-file] --show U+XXXX ...\n"
            "  %s [corpus-file] generate <start-or-prefix> <count> <max-len> [-v] [--seed N] [--temp alpha]\n"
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

/*
 * 把一个 UTF-8 字符串解析成若干个图字符（汉字或中文逗号）。
 * 整个字符串必须全部由 3 字节汉字/逗号组成，否则返回 0。
 */
static int parse_utf8_graph_text(const char *text, unsigned long *out,
                                 int max_count, int *out_count)
{
    const unsigned char *s = (const unsigned char *)text;
    size_t len = strlen(text);
    size_t pos = 0;
    int count = 0;

    if (len == 0) {
        return 0;
    }

    while (pos < len) {
        unsigned long cp;

        if (len - pos < 3u ||
            s[pos] < 0xE0u || s[pos] > 0xEFu ||
            (s[pos + 1] & 0xC0u) != 0x80u ||
            (s[pos + 2] & 0xC0u) != 0x80u) {
            return 0;
        }

        cp = ((unsigned long)(s[pos] & 0x0Fu) << 12) |
             ((unsigned long)(s[pos + 1] & 0x3Fu) << 6) |
             (unsigned long)(s[pos + 2] & 0x3Fu);

        if (!is_supported_codepoint(cp) || count >= max_count) {
            return 0;
        }

        out[count++] = cp;
        pos += 3;
    }

    *out_count = count;
    return 1;
}

#ifdef _WIN32
/*
 * 把 Windows 命令行传入的 ANSI（通常是 GBK）字符串解析成若干个图字符。
 * 例如：graph.exe generate 床前明月 5 30
 */
static int parse_ansi_graph_text(const char *text, unsigned long *out,
                                 int max_count, int *out_count)
{
    int wide_len;
    wchar_t *wide;
    int i;
    int count = 0;

    wide_len = MultiByteToWideChar(CP_ACP, 0, text, -1, NULL, 0);
    if (wide_len <= 1 || wide_len - 1 > max_count) {
        return 0;
    }

    wide = (wchar_t *)malloc((size_t)wide_len * sizeof(wchar_t));
    if (wide == NULL) {
        return 0;
    }
    if (MultiByteToWideChar(CP_ACP, 0, text, -1, wide, wide_len) == 0) {
        free(wide);
        return 0;
    }

    for (i = 0; i < wide_len - 1; i++) {
        unsigned long cp = (unsigned long)wide[i];

        if (!is_supported_codepoint(cp)) {
            free(wide);
            return 0;
        }
        out[count++] = cp;
    }

    free(wide);
    *out_count = count;
    return 1;
}
#endif

/*
 * 解析 generate 的起始参数，支持三种写法：
 *   1. 单个十六进制码点：4F60、0x4F60、U+4F60；
 *   2. UTF-8 字符串，可以是多个汉字/中文逗号，如“床前明月”；
 *   3. Windows 下命令行传入的 ANSI/GBK 字符串，如“床前明月”。
 * 普通单个汉字/逗号是第 2 种（或第 3 种）的特例。
 */
static int parse_prefix_codepoints(const char *text, unsigned long *out,
                                   int max_count, int *out_count)
{
    unsigned long single;

    if (parse_hex_codepoint(text, &single)) {
        out[0] = single;
        *out_count = 1;
        return 1;
    }
    if (parse_utf8_graph_text(text, out, max_count, out_count)) {
        return 1;
    }
#ifdef _WIN32
    if (parse_ansi_graph_text(text, out, max_count, out_count)) {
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

/*
 * 打印提示符并从 stdin 读入一行，去掉行尾换行和首尾空白。
 * 返回 1 表示读到一行；返回 0 表示输入结束（EOF）。
 */
static int read_input_line(const char *prompt, char *buffer, size_t size)
{
    size_t len;
    char *start;

    printf("%s", prompt);
    fflush(stdout);

    if (fgets(buffer, (int)size, stdin) == NULL) {
        return 0;
    }

    len = strlen(buffer);
    while (len > 0 &&
           (buffer[len - 1] == '\n' || buffer[len - 1] == '\r' ||
            buffer[len - 1] == ' ' || buffer[len - 1] == '\t')) {
        buffer[--len] = '\0';
    }

    start = buffer;
    while (*start == ' ' || *start == '\t') {
        start++;
    }
    if (start != buffer) {
        memmove(buffer, start, strlen(start) + 1);
    }
    return 1;
}

/* 解析菜单编号（非负整数） */
static int parse_menu_int(const char *text, int *out_value)
{
    char *end = NULL;
    long value;

    if (text[0] == '\0') {
        return 0;
    }
    errno = 0;
    value = strtol(text, &end, 10);
    if (text == end || *end != '\0' || errno != 0 ||
        value < 0 || value > INT_MAX) {
        return 0;
    }

    *out_value = (int)value;
    return 1;
}

/* 菜单 1：输入一个前缀，连续生成若干句 */
static void menu_generate(void)
{
    char line[1024];
    unsigned long prefix_cps[MAX_PREFIX_CHARS];
    int prefix_len = 0;
    int sentence_count = 0;
    int max_len = MENU_DEFAULT_MAX_LEN;
    double temperature = MENU_DEFAULT_TEMPERATURE;
    int i;

    if (!read_input_line("起始字/前缀: ", line, sizeof(line))) {
        return;
    }
    if (line[0] == '\0') {
        printf("已取消。\n");
        return;
    }
    if (!parse_prefix_codepoints(line, prefix_cps,
                                 MAX_PREFIX_CHARS, &prefix_len)) {
        printf("输入无效：请输入汉字、中文逗号或 U+XXXX 码点。\n");
        return;
    }
    for (i = 0; i < prefix_len; i++) {
        if (!graph_contains_codepoint(prefix_cps[i])) {
            printf("错误：第 %d 个字 (U+%04lX) 不在语料图中。\n",
                   i + 1, prefix_cps[i]);
            return;
        }
    }

    if (!read_input_line("生成几句: ", line, sizeof(line))) {
        return;
    }
    if (!parse_positive_int(line, &sentence_count)) {
        printf("无效的句数。\n");
        return;
    }

    /* 最大长度：直接回车使用默认值 30 */
    if (!read_input_line("每句最大长度 [30]: ", line, sizeof(line))) {
        return;
    }
    if (line[0] != '\0') {
        if (!parse_positive_int(line, &max_len)) {
            printf("无效的最大长度（需为正整数）。\n");
            return;
        }
    }

    /* 温度：直接回车使用默认值 1.0 */
    if (!read_input_line("温度 [1.0]: ", line, sizeof(line))) {
        return;
    }
    if (line[0] != '\0') {
        if (!parse_positive_double(line, &temperature)) {
            printf("无效的温度（需为正数）。\n");
            return;
        }
    }

    graph_apply_temperature(temperature);

    printf("------------------------------\n");
    for (i = 0; i < sentence_count; i++) {
        generate_from_prefix(prefix_cps, prefix_len, max_len);
    }
    printf("------------------------------\n");
}

/* 菜单 2：输入起点字和终点字，求最可能路径 */
static void menu_best_path(void)
{
    char line[256];
    unsigned long start_cp;
    unsigned long end_cp;

    if (!read_input_line("起始字: ", line, sizeof(line))) {
        return;
    }
    if (!parse_start_codepoint(line, &start_cp)) {
        printf("无效的起始字：请输入一个汉字、中文逗号或 U+XXXX。\n");
        return;
    }
    if (!read_input_line("终点字: ", line, sizeof(line))) {
        return;
    }
    if (!parse_start_codepoint(line, &end_cp)) {
        printf("无效的终点字：请输入一个汉字、中文逗号或 U+XXXX。\n");
        return;
    }

    graph_print_most_likely_path((int)start_cp, (int)end_cp);
}

/* 菜单 3：查看某个字的所有后续字及概率 */
static void menu_show_vertex(void)
{
    char line[256];
    unsigned long cp;
    int vertex_index;

    if (!read_input_line("查询哪个字: ", line, sizeof(line))) {
        return;
    }
    if (!parse_start_codepoint(line, &cp)) {
        printf("无效的字符：请输入一个汉字、中文逗号或 U+XXXX。\n");
        return;
    }
    if (!graph_contains_codepoint(cp)) {
        printf("字符 U+%04lX 不在语料图中。\n", cp);
        return;
    }

    vertex_index = (cp == COMMA_CODEPOINT)
                       ? COMMA_INDEX
                       : (int)(cp - CJK_FIRST);
    graph_print_vertex_probabilities(vertex_index);
}

/* 菜单式交互入口（不带动作参数运行程序时进入） */
static void run_interactive_menu(const char *corpus_path)
{
    char line[256];
    int choice;
    int vertex_count = graph_get_vertex_count();
    long character_edges = graph_get_character_edge_count();
    double average_out_degree = 0.0;

    if (vertex_count > 0) {
        average_out_degree = (double)character_edges / (double)vertex_count;
    }

    srand(DEFAULT_SEED);

    printf("=== 字符级语言模型 (bigram / 二阶) ===\n");
    printf("载入语料 %s\n", corpus_path);
    printf("顶点 %d   边 %ld   平均出度 %.1f\n",
           vertex_count, character_edges, average_out_degree);

    for (;;) {
        printf("\n1) 生成文本\n");
        printf("2) 求最可能路径\n");
        printf("3) 查某个字的后续字\n");
        printf("4) 统计信息\n");
        printf("0) 退出\n");

        if (!read_input_line("请选择 > ", line, sizeof(line))) {
            printf("\n");
            break;
        }
        if (line[0] == '\0') {
            continue;
        }
        if (!parse_menu_int(line, &choice)) {
            printf("无效的选择，请输入 0-4。\n");
            continue;
        }

        if (choice == 0) {
            printf("再见。\n");
            break;
        }

        switch (choice) {
        case 1:
            menu_generate();
            break;
        case 2:
            menu_best_path();
            break;
        case 3:
            menu_show_vertex();
            break;
        case 4:
            graph_print_stats();
            break;
        default:
            printf("无效的选择，请输入 0-4。\n");
            break;
        }

        if (feof(stdin)) {
            break;
        }
    }
}

int main(int argc, char *argv[])
{
    const char *program = (argc > 0) ? argv[0] : "graph";
    const char *corpus_path = "corpus.txt";
    int argi = 1;
    int mode = 0; /* 0=交互菜单，1=--show，2=generate，3=best/path */
    unsigned long start_cp = 0;
    int sentence_count = 0;
    int max_len = 0;
    unsigned int seed = DEFAULT_SEED;
    double temperature = 1.0;
    int verbose = 0;
    int i;
    unsigned long end_cp = 0;
    int exit_code = 0;
    unsigned long prefix_cps[MAX_PREFIX_CHARS];
    int prefix_len = 0;

#ifdef _WIN32
    /*
     * 本程序会打印汉字。将控制台输出代码页设为 UTF-8，
     * 避免 Windows 默认代码页导致汉字乱码；
     * 输入代码页也设为 UTF-8，保证交互菜单里 fgets 读到的是 UTF-8 汉字。
     */
    (void)SetConsoleOutputCP(CP_UTF8);
    (void)SetConsoleCP(CP_UTF8);
#endif

    if (argc > 1 &&
        (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        print_usage(program);
        return 0;
    }

    /*
     * 用法：
     *   graph.exe                     （默认读 corpus.txt，进入交互菜单）
     *   graph.exe 语料文件            （进入交互菜单）
     *   graph.exe [语料文件] --show U+4F60 ...
     *   graph.exe [语料文件] generate 你 5 30 -v --seed 123
     *   graph.exe [语料文件] generate 床前明月 5 30 --temp 0.8
     *   graph.exe [语料文件] best 你 界
     *
     * 不带动作参数时进入菜单式交互（答辩演示用）。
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
            fprintf(stderr, "generate needs: <start-or-prefix> <count> <max-len>\n");
            print_usage(program);
            return 1;
        }

        if (!parse_prefix_codepoints(argv[argi], prefix_cps,
                                     MAX_PREFIX_CHARS, &prefix_len)) {
            fprintf(stderr,
                    "Invalid start character/prefix \"%s\"; use Chinese characters, comma, or hex U+XXXX.\n",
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
        run_interactive_menu(corpus_path);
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
        for (i = 0; i < prefix_len; i++) {
            if (!graph_contains_codepoint(prefix_cps[i])) {
                fprintf(stderr,
                        "Character U+%04lX at position %d is not in the graph.\n",
                        prefix_cps[i], i + 1);
                graph_free();
                return 1;
            }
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
            generate_from_prefix(prefix_cps, prefix_len, max_len);
        }
    } else {
        if (!graph_print_most_likely_path((int)start_cp, (int)end_cp)) {
            exit_code = 1;
        }
    }

    graph_free();
    return exit_code;
}
