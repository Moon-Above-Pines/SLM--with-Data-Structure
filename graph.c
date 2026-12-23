#include "graph.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * 静态顶点表：20992 个汉字槽位 + 1 个中文逗号槽位。
 * 汉字下标直接对应码点偏移；逗号放在 COMMA_INDEX。
 */
static struct Vertex vertices[VERTEX_SLOTS];

/*
 * 死胡同标记：1 表示该顶点没有指向“真实顶点”的出边。
 * 用单独数组保存，不修改题目规定的 struct Vertex 字段。
 */
static unsigned char dead_end[VERTEX_SLOTS];

/*
 * “最可能路径”计算用的临时空间。
 * old_to_new 把原始下标映射为 BFS 压缩后的 0..k-1；
 * new_to_old 是反方向映射；bfs_queue 是 BFS 队列。
 */
static int old_to_new[VERTEX_SLOTS];
static int new_to_old[VERTEX_SLOTS];
static int bfs_queue[VERTEX_SLOTS];

/*
 * BOS（句首）上下文：
 * bos_first[f] 记录“句首第一个字是 f”时，第二个字的分布。
 * 它和二阶状态 (a,b) 的三元组子链表一样，使用 TriEdge 结点。
 */
static struct TriEdge *bos_first[VERTEX_SLOTS];

static int vertex_count = 0;
static long edge_count = 0;           /* 总边数，包含结束边 */
static long character_edge_count = 0; /* 指向真实顶点的边数 */
static long end_edge_count = 0;       /* 指向 END_VERTEX 的边数 */
static long transition_total = 0;     /* 转移总次数，包含句尾转移 */
static long tri_edge_count = 0;       /* 二阶三元组边数 */
static long tri_transition_total = 0; /* 二阶转移总次数 */
static long bos_edge_count = 0;       /* BOS 边数 */
static long bos_transition_total = 0; /* BOS 转移总次数 */
static int dead_end_count = 0;
static int generation_verbose = 0;

/*
 * 从文件中读取一个 UTF-8 字符。
 * 返回 1 表示读到一个码点（非法序列返回替换符 U+FFFD）；
 * 返回 0 表示文件结束。
 */
static int read_utf8_codepoint(FILE *fp, unsigned long *out_cp)
{
    int b0;
    int b;
    unsigned long cp;
    unsigned long min_cp;
    size_t need;
    size_t i;

    b0 = fgetc(fp);
    if (b0 == EOF) {
        return 0;
    }

    /* ASCII 字符 */
    if (b0 < 0x80) {
        *out_cp = (unsigned long)b0;
        return 1;
    }

    /* 根据首字节判断 UTF-8 序列长度 */
    if ((b0 & 0xE0) == 0xC0) {
        need = 2;
        cp = (unsigned long)(b0 & 0x1F);
        min_cp = 0x80UL;
    } else if ((b0 & 0xF0) == 0xE0) {
        need = 3;
        cp = (unsigned long)(b0 & 0x0F);
        min_cp = 0x800UL;
    } else if ((b0 & 0xF8) == 0xF0) {
        need = 4;
        cp = (unsigned long)(b0 & 0x07);
        min_cp = 0x10000UL;
    } else {
        *out_cp = 0xFFFDUL; /* 非法首字节 */
        return 1;
    }

    for (i = 1; i < need; i++) {
        b = fgetc(fp);
        if (b == EOF || (b & 0xC0) != 0x80) {
            /*
             * 如果后面的字节不是续字节，把它退回去，
             * 让下一次循环仍能识别它（例如换行符）。
             */
            if (b != EOF) {
                (void)ungetc(b, fp);
            }
            *out_cp = 0xFFFDUL;
            return 1;
        }
        cp = (cp << 6) | (unsigned long)(b & 0x3F);
    }

    /* 排除过长编码、代理码点和超出 Unicode 范围的码点 */
    if (cp < min_cp || cp > 0x10FFFFUL ||
        (cp >= 0xD800UL && cp <= 0xDFFFUL)) {
        *out_cp = 0xFFFDUL;
        return 1;
    }

    *out_cp = cp;
    return 1;
}

/*
 * 码点 -> 顶点下标。
 * 汉字：cp - 0x4E00；中文逗号：COMMA_INDEX。
 * 不属于这两类的返回 -1。
 */
static int codepoint_to_index(unsigned long cp)
{
    if (cp >= CJK_FIRST && cp <= CJK_LAST) {
        return (int)(cp - CJK_FIRST);
    }
    if (cp == COMMA_CODEPOINT) {
        return COMMA_INDEX;
    }
    return -1;
}

/* 顶点下标 -> 码点，供打印使用 */
static unsigned long index_to_codepoint(int index)
{
    if (index == COMMA_INDEX) {
        return COMMA_CODEPOINT;
    }
    return CJK_FIRST + (unsigned long)index;
}

/*
 * 标记一个顶点已经出现，并把 3 字节 UTF-8 写入顶点表。
 * 参数 index：汉字为“码点 - 0x4E00”，中文逗号为 COMMA_INDEX。
 */
static void mark_vertex(int index)
{
    unsigned long cp;

    if (vertices[index].utf8[0] != '\0') {
        return; /* 之前已经标记过 */
    }

    cp = index_to_codepoint(index);
    vertices[index].utf8[0] = (char)(0xE0u | (cp >> 12));
    vertices[index].utf8[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    vertices[index].utf8[2] = (char)(0x80u | (cp & 0x3Fu));
    vertices[index].utf8[3] = '\0';

    vertex_count++;
}

/*
 * 添加或合并一条有向边：
 *   1. 先线性扫描 from 的出边链表，找是否已有 to；
 *   2. 找到则 freq++，不新建结点；
 *   3. 找不到则 malloc 一个新边结点，追加到链表末尾。
 * to == END_VERTEX 时表示句子结束边，同样参与频次和 out_total。
 */
static struct Edge *add_edge(int from, int to)
{
    struct Edge *current = vertices[from].first;
    struct Edge *tail = NULL;
    struct Edge *edge;

    while (current != NULL) {
        if (current->to == to) {
            current->freq++;
            vertices[from].out_total++;
            return current;
        }
        tail = current;
        current = current->next;
    }

    edge = (struct Edge *)malloc(sizeof(*edge));
    if (edge == NULL) {
        return NULL;
    }

    edge->to = to;
    edge->freq = 1;
    edge->prob = 0.0;
    edge->pw = 0.0;
    edge->tri_first = NULL;
    edge->next = NULL;

    if (tail == NULL) {
        vertices[from].first = edge;
    } else {
        tail->next = edge; /* 追加到链表末尾 */
    }

    vertices[from].out_total++;
    edge_count++;
    if (to == END_VERTEX) {
        end_edge_count++;
    } else {
        character_edge_count++;
    }

    return edge;
}

/*
 * 在一条二字边 (a,b) 的子链表中添加下一个字 c。
 * 同一个三元组只保留一个结点，频次累加到 freq。
 */
static int add_tri_edge(struct Edge *state_edge, int to)
{
    struct TriEdge *current = state_edge->tri_first;
    struct TriEdge *tail = NULL;
    struct TriEdge *tri;

    while (current != NULL) {
        if (current->to == to) {
            current->freq++;
            return 1;
        }
        tail = current;
        current = current->next;
    }

    tri = (struct TriEdge *)malloc(sizeof(*tri));
    if (tri == NULL) {
        return 0;
    }

    tri->to = to;
    tri->freq = 1;
    tri->prob = 0.0;
    tri->pw = 0.0;
    tri->next = NULL;

    if (tail == NULL) {
        state_edge->tri_first = tri;
    } else {
        tail->next = tri;
    }

    tri_edge_count++;
    return 1;
}

/*
 * 添加 BOS 转移：句首第一个字为 first，第二个字为 to。
 * to == END_VERTEX 表示这一行只有一个字。
 */
static int add_bos_edge(int first, int to)
{
    struct TriEdge *current = bos_first[first];
    struct TriEdge *tail = NULL;
    struct TriEdge *tri;

    while (current != NULL) {
        if (current->to == to) {
            current->freq++;
            return 1;
        }
        tail = current;
        current = current->next;
    }

    tri = (struct TriEdge *)malloc(sizeof(*tri));
    if (tri == NULL) {
        return 0;
    }

    tri->to = to;
    tri->freq = 1;
    tri->prob = 0.0;
    tri->pw = 0.0;
    tri->next = NULL;

    if (tail == NULL) {
        bos_first[first] = tri;
    } else {
        tail->next = tri;
    }

    bos_edge_count++;
    return 1;
}

/*
 * 给当前句子的最后一个字符补一条指向 END_VERTEX 的边；
 * 如果当前句子的最后两个字形成了一个二元组状态，
 * 还要在该状态的子链表里补一条 END 边。
 */
static int finish_sentence(int previous, struct Edge *previous_edge)
{
    if (previous < 0) {
        return 1; /* 空句，不需要结束边 */
    }
    if (add_edge(previous, END_VERTEX) == NULL) {
        return 0;
    }
    transition_total++;

    if (previous_edge != NULL) {
        if (!add_tri_edge(previous_edge, END_VERTEX)) {
            return 0;
        }
        tri_transition_total++;
    }

    return 1;
}

/*
 * 结束当前行：
 *   - 一阶 END 边；
 *   - 二阶 END 边；
 *   - 如果整行只有一个字，还要记录“句首第一个字后直接结束”的 BOS 转移。
 */
static int finish_line(int previous, struct Edge *previous_edge,
                       int first_char, int line_pos)
{
    if (!finish_sentence(previous, previous_edge)) {
        return 0;
    }

    if (line_pos == 1 && first_char >= 0) {
        if (!add_bos_edge(first_char, END_VERTEX)) {
            return 0;
        }
        bos_transition_total++;
    }

    return 1;
}

/*
 * 标记死胡同：
 * 没有指向真实顶点的出边（最多只有指向 END_VERTEX 的边）。
 * 这种顶点通常就是“只在句末出现”的字。
 */
static void mark_dead_ends(void)
{
    size_t i;

    dead_end_count = 0;
    memset(dead_end, 0, sizeof(dead_end));

    for (i = 0; i < VERTEX_SLOTS; i++) {
        struct Edge *edge;
        int has_character_edge = 0;

        if (vertices[i].utf8[0] == '\0') {
            continue;
        }

        edge = vertices[i].first;
        while (edge != NULL) {
            if (edge->to != END_VERTEX) {
                has_character_edge = 1;
                break;
            }
            edge = edge->next;
        }

        if (!has_character_edge) {
            dead_end[i] = 1;
            dead_end_count++;
        }
    }
}

/* 归一化一条二阶链表（三元组状态或 BOS 状态） */
static void normalize_tri_list(struct TriEdge *first)
{
    struct TriEdge *tri;
    long total = 0;

    for (tri = first; tri != NULL; tri = tri->next) {
        total += tri->freq;
    }
    if (total <= 0) {
        return;
    }

    for (tri = first; tri != NULL; tri = tri->next) {
        tri->prob = (double)tri->freq / (double)total;
        tri->pw = tri->prob;
    }
}

/*
 * 归一化：对每条一阶出边计算
 *     prob = freq / 起点的 out_total
 * out_total 已经包含指向 END_VERTEX 的句子结束边，所以结束边
 * 也参与分母。
 * 每条一阶边还挂着一个二阶子链表，也按同样的方式归一化：
 *     tri.prob = tri.freq / 该二元组状态的所有后继频次之和
 * bos_first[i] 是 BOS 条件分布，同样归一化。
 */
void normalize(void)
{
    size_t i;

    for (i = 0; i < VERTEX_SLOTS; i++) {
        struct Edge *edge;

        if (vertices[i].first != NULL) {
            if (vertices[i].out_total <= 0) {
                /* 理论上不会发生；保险起见把概率清空 */
                for (edge = vertices[i].first; edge != NULL; edge = edge->next) {
                    edge->prob = 0.0;
                    edge->pw = 0.0;
                    normalize_tri_list(edge->tri_first);
                }
            } else {
                for (edge = vertices[i].first; edge != NULL; edge = edge->next) {
                    edge->prob = (double)edge->freq /
                                 (double)vertices[i].out_total;
                    edge->pw = edge->prob;
                    normalize_tri_list(edge->tri_first);
                }
            }
        }

        normalize_tri_list(bos_first[i]);
    }
}

/* 一条二阶/BOS 链表恢复原概率 */
static void reset_tri_temperature(struct TriEdge *first)
{
    struct TriEdge *tri;

    for (tri = first; tri != NULL; tri = tri->next) {
        tri->pw = tri->prob;
    }
}

/* 对一条二阶/BOS 链表应用温度 */
static void apply_tri_temperature(struct TriEdge *first, double alpha)
{
    struct TriEdge *tri;
    double sum = 0.0;

    for (tri = first; tri != NULL; tri = tri->next) {
        tri->pw = pow(tri->prob, alpha);
        sum += tri->pw;
    }

    if (sum > 0.0) {
        for (tri = first; tri != NULL; tri = tri->next) {
            tri->pw /= sum;
        }
    } else {
        for (tri = first; tri != NULL; tri = tri->next) {
            tri->pw = tri->prob;
        }
    }
}

/*
 * 温度调整：
 *     pw_i = prob_i^alpha / sum(prob_j^alpha)
 * 结束边也在这个分母中一起参与。
 * 同时处理一阶 Edge、二阶三元组链路和 BOS 链路。
 * 原始 prob 不变，方便重复换温度或继续使用 --show / 最可能路径。
 */
void graph_apply_temperature(double alpha)
{
    size_t i;

    if (!(alpha > 0.0) || !isfinite(alpha)) {
        /* 非法温度：退回原始概率，避免出现 NaN */
        for (i = 0; i < VERTEX_SLOTS; i++) {
            struct Edge *edge;

            for (edge = vertices[i].first; edge != NULL; edge = edge->next) {
                edge->pw = edge->prob;
                reset_tri_temperature(edge->tri_first);
            }
            reset_tri_temperature(bos_first[i]);
        }
        return;
    }

    for (i = 0; i < VERTEX_SLOTS; i++) {
        struct Edge *edge;
        double sum = 0.0;

        for (edge = vertices[i].first; edge != NULL; edge = edge->next) {
            edge->pw = pow(edge->prob, alpha);
            sum += edge->pw;
        }

        if (sum > 0.0) {
            for (edge = vertices[i].first; edge != NULL; edge = edge->next) {
                edge->pw /= sum;
            }
        } else {
            /* 极端情况下全部下溢为 0，退回原始概率 */
            for (edge = vertices[i].first; edge != NULL; edge = edge->next) {
                edge->pw = edge->prob;
            }
        }

        for (edge = vertices[i].first; edge != NULL; edge = edge->next) {
            apply_tri_temperature(edge->tri_first, alpha);
        }
        apply_tri_temperature(bos_first[i], alpha);
    }
}

int graph_build_from_corpus(const char *path)
{
    FILE *fp;
    unsigned long cp;
    int previous = -1;
    struct Edge *previous_edge = NULL;
    int first_char = -1;
    int line_pos = 0;
    int status;
    int ok = 1;

    graph_free(); /* 允许重复建图，先清空旧图 */

    fp = fopen(path, "rb");
    if (fp == NULL) {
        fprintf(stderr, "Cannot open corpus file \"%s\": %s\n",
                path, strerror(errno));
        return 0;
    }

    while ((status = read_utf8_codepoint(fp, &cp)) == 1) {
        int current = codepoint_to_index(cp);

        if (current >= 0) {
            mark_vertex(current);

            /* previous >= 0 说明前一个字符也是有效字符 */
            if (previous >= 0) {
                struct Edge *edge = add_edge(previous, current);

                if (edge == NULL) {
                    fprintf(stderr, "Out of memory while adding an edge.\n");
                    ok = 0;
                    break;
                }
                transition_total++;

                /*
                 * previous_edge 是“再前一个字 -> 前一个字”的边，
                 * 它代表二阶状态。当前字正好是这个状态的第三个字。
                 */
                if (previous_edge != NULL) {
                    if (!add_tri_edge(previous_edge, current)) {
                        fprintf(stderr,
                                "Out of memory while adding a trigram edge.\n");
                        ok = 0;
                        break;
                    }
                    tri_transition_total++;
                }
                previous_edge = edge;

                /* 当前行读到第二个字：记录 BOS 条件转移 */
                if (line_pos == 1) {
                    if (!add_bos_edge(first_char, current)) {
                        fprintf(stderr,
                                "Out of memory while adding a BOS edge.\n");
                        ok = 0;
                        break;
                    }
                    bos_transition_total++;
                }
                line_pos++;
            } else {
                previous_edge = NULL;
                first_char = current;
                line_pos = 1;
            }
            previous = current;
        } else if (cp == '\n' || cp == '\r' ||
                   cp == 0x3002UL || cp == 0xFF01UL || cp == 0xFF1FUL) {
            /*
             * 换行或中文句末标点表示句子结束：给最后一个字符加一条
             * 结束边。同时处理 LF、CR、CRLF；previous 置 -1 后，
             * 紧接着的另一个结束符不会再重复添加结束边。
             * 正常情况下 corpus.txt 已由 clean.c 把句末标点转成换行，
             * 这里兼容直接手写的带标点语料。
             */
            if (!finish_line(previous, previous_edge,
                             first_char, line_pos)) {
                fprintf(stderr, "Out of memory while adding an end edge.\n");
                ok = 0;
                break;
            }
            previous = -1;
            previous_edge = NULL;
            first_char = -1;
            line_pos = 0;
        } else {
            /*
             * ASCII 其他字符、顿号、非汉字字符以及其他标点
             * 作为分隔符处理，不允许跨过去建立转移边。
             */
            previous = -1;
            previous_edge = NULL;
            first_char = -1;
            line_pos = 0;
        }
    }

    /* 文件最后一行没有换行符时，文件末尾也算句子结束 */
    if (ok && previous >= 0) {
        if (!finish_line(previous, previous_edge, first_char, line_pos)) {
            fprintf(stderr, "Out of memory while adding an end edge.\n");
            ok = 0;
        }
    }

    if (ok && ferror(fp)) {
        fprintf(stderr, "Error while reading \"%s\".\n", path);
        ok = 0;
    }
    if (fclose(fp) != 0) {
        fprintf(stderr, "Error while closing \"%s\".\n", path);
        ok = 0;
    }

    if (!ok) {
        graph_free();
        return 0;
    }

    mark_dead_ends();
    normalize();
    return 1;
}

void graph_free(void)
{
    size_t i;

    for (i = 0; i < VERTEX_SLOTS; i++) {
        struct Edge *edge = vertices[i].first;
        struct TriEdge *bos = bos_first[i];

        while (bos != NULL) {
            struct TriEdge *bos_next = bos->next;
            free(bos);
            bos = bos_next;
        }
        bos_first[i] = NULL;

        while (edge != NULL) {
            struct Edge *next = edge->next;
            struct TriEdge *tri = edge->tri_first;

            while (tri != NULL) {
                struct TriEdge *tri_next = tri->next;
                free(tri);
                tri = tri_next;
            }

            free(edge);
            edge = next;
        }

        memset(&vertices[i], 0, sizeof(vertices[i]));
    }

    memset(dead_end, 0, sizeof(dead_end));

    vertex_count = 0;
    edge_count = 0;
    character_edge_count = 0;
    end_edge_count = 0;
    transition_total = 0;
    tri_edge_count = 0;
    tri_transition_total = 0;
    bos_edge_count = 0;
    bos_transition_total = 0;
    dead_end_count = 0;
}

/* 统计某个顶点指向真实顶点（汉字或中文逗号）的出边条数（不算结束边） */
static int character_out_degree(int index)
{
    const struct Edge *edge = vertices[index].first;
    int degree = 0;

    while (edge != NULL) {
        if (edge->to != END_VERTEX) {
            degree++;
        }
        edge = edge->next;
    }

    return degree;
}

void graph_print_stats(void)
{
    int max_out_degree = 0;
    int max_out_count = 0;
    double average_character_out_edges = 0.0;
    size_t i;

    for (i = 0; i < VERTEX_SLOTS; i++) {
        int degree;

        if (vertices[i].utf8[0] == '\0') {
            continue;
        }

        degree = character_out_degree((int)i);
        if (degree > max_out_degree) {
            max_out_degree = degree;
            max_out_count = 1;
        } else if (degree == max_out_degree) {
            max_out_count++;
        }
    }

    if (vertex_count > 0) {
        average_character_out_edges =
            (double)character_edge_count / (double)vertex_count;
    }

    printf("Vertices                    : %d\n", vertex_count);
    printf("Character edges             : %ld\n", character_edge_count);
    printf("End edges                   : %ld\n", end_edge_count);
    printf("Total edges                 : %ld\n", edge_count);
    printf("Transitions (incl. END)     : %ld\n", transition_total);
    printf("Trigram edges               : %ld\n", tri_edge_count);
    printf("Trigram transitions         : %ld\n", tri_transition_total);
    printf("BOS edges                   : %ld\n", bos_edge_count);
    printf("BOS transitions             : %ld\n", bos_transition_total);

    printf("Max character out-degree    : %d", max_out_degree);
    if (vertex_count == 0) {
        printf(" (no vertices)");
    } else if (max_out_degree == 0) {
        printf(" (no character edges; all %d vertices are dead ends)",
               max_out_count);
    } else {
        int printed = 0;

        printf(" (%d char%s:", max_out_count, max_out_count == 1 ? "" : "s");
        for (i = 0; i < VERTEX_SLOTS; i++) {
            if (vertices[i].utf8[0] != '\0' &&
                character_out_degree((int)i) == max_out_degree) {
                printf("%s%s (U+%04lX)",
                       printed == 0 ? " " : ", ",
                       vertices[i].utf8,
                       index_to_codepoint((int)i));
                printed = 1;
            }
        }
        printf(")");
    }
    printf("\n");

    printf("Zero out-degree (dead ends) : %d\n", dead_end_count);
    printf("Average character out-edges : %.2f per vertex\n",
           average_character_out_edges);
}

int graph_is_dead_end(int index)
{
    if (index < 0 || index >= (int)VERTEX_SLOTS) {
        return 0;
    }
    return dead_end[index] != 0;
}

int graph_contains_codepoint(unsigned long cp)
{
    int index = codepoint_to_index(cp);

    if (index < 0) {
        return 0;
    }
    return vertices[index].utf8[0] != '\0';
}

void graph_set_generation_verbose(int enabled)
{
    generation_verbose = (enabled != 0);
}

/*
 * 在当前顶点的出边链表中线性扫描，按温度调整后的 pw 抽一条边。
 * 用 rand()/RAND_MAX 得到一个 [0,1] 上的数，累加概率并比较；
 * 不排序、不二分、不使用堆或优先队列。
 */
static const struct Edge *choose_next_edge(int index, double *out_random)
{
    const struct Edge *edge = vertices[index].first;
    const struct Edge *chosen = NULL;
    double cumulative = 0.0;
    double random_value = (double)rand() / (double)RAND_MAX;

    *out_random = random_value;

    while (edge != NULL) {
        cumulative += edge->pw;
        chosen = edge; /* 兜底：若浮点误差导致累加和略小于 1，选最后一条 */
        if (random_value < cumulative) {
            break;
        }
        edge = edge->next;
    }

    return chosen;
}

/* 在 from 的一阶出边链表中查找指向 to 的边 */
static const struct Edge *find_edge(int from, int to)
{
    const struct Edge *edge = vertices[from].first;

    while (edge != NULL) {
        if (edge->to == to) {
            return edge;
        }
        edge = edge->next;
    }

    return NULL;
}

/*
 * 在一个 TriEdge 链表（二阶状态或 BOS 状态）中线性扫描抽样。
 * 链表为空时返回 NULL，调用方回退到一阶模型。
 */
static const struct TriEdge *choose_next_tri_list(
    const struct TriEdge *tri, double *out_random)
{
    const struct TriEdge *chosen = NULL;
    double cumulative = 0.0;
    double random_value;

    if (tri == NULL) {
        return NULL;
    }

    random_value = (double)rand() / (double)RAND_MAX;
    *out_random = random_value;

    while (tri != NULL) {
        cumulative += tri->pw;
        chosen = tri;
        if (random_value < cumulative) {
            break;
        }
        tri = tri->next;
    }

    return chosen;
}

void generate_from_prefix(const unsigned long *prefix_cps,
                          int prefix_len, int max_len)
{
    int current;
    const struct Edge *state_edge;
    char *sentence;
    size_t byte_length;
    size_t capacity_chars;
    int length;
    int step;
    int i;

    if (max_len <= 0) {
        fprintf(stderr, "generate: max_len must be positive.\n");
        return;
    }
    if (prefix_len <= 0) {
        fprintf(stderr, "generate: prefix must contain at least one character.\n");
        return;
    }

    /* 先确认前缀中的每个字符都在图中 */
    for (i = 0; i < prefix_len; i++) {
        int index = codepoint_to_index(prefix_cps[i]);

        if (index < 0 || vertices[index].utf8[0] == '\0') {
            fprintf(stderr,
                    "generate: character U+%04lX at position %d is not in the graph.\n",
                    prefix_cps[i], i + 1);
            return;
        }
    }

    /* 汉字和中文逗号在 UTF-8 中都占 3 字节，预留 1 个字节放 '\0'。
     * 前缀可能比 max_len 还长，此时原样输出前缀，所以缓冲区取两者较大值。 */
    capacity_chars = (size_t)((prefix_len > max_len) ? prefix_len : max_len);
    sentence = (char *)malloc(capacity_chars * 3u + 1u);
    if (sentence == NULL) {
        fprintf(stderr, "generate: out of memory.\n");
        return;
    }

    /* 先把给定前缀原样放进结果缓冲区 */
    byte_length = 0;
    for (i = 0; i < prefix_len; i++) {
        int index = codepoint_to_index(prefix_cps[i]);

        memcpy(sentence + byte_length, vertices[index].utf8, 3u);
        byte_length += 3u;
    }
    sentence[byte_length] = '\0';
    length = prefix_len;
    step = 0;
    current = codepoint_to_index(prefix_cps[prefix_len - 1]);

    /*
     * 前缀最后两个字构成当前二阶状态 (a,b)：
     * 若语料中出现过边 a -> b，则它的 tri_first 就是 P(c | a,b) 的分布。
     * 若边不存在（前缀跨了一个语料中没见过的二元组），state_edge 为 NULL，
     * 下一步会自然回退到最后一个字的一阶分布。
     */
    state_edge = NULL;
    if (prefix_len >= 2) {
        int previous_index = codepoint_to_index(prefix_cps[prefix_len - 2]);

        state_edge = find_edge(previous_index, current);
    }

    if (generation_verbose) {
        fprintf(stderr, "generate: prefix=%s (%d chars), max_len=%d\n",
                sentence, prefix_len, max_len);
    }

    while (length < max_len) {
        const struct Edge *edge = NULL;
        const struct TriEdge *tri_edge = NULL;
        double random_value = 0.0;
        int from;
        int used_tri = 0;
        int tri_mode = 0; /* 1=BOS，2=二阶 */

        /* 死胡同：没有指向真实顶点的出边 */
        if (dead_end[current]) {
            if (generation_verbose) {
                fprintf(stderr, "  dead end at %s (U+%04lX), stop\n",
                        vertices[current].utf8,
                        index_to_codepoint(current));
            }
            break;
        }

        from = current;

        /*
         * 1. 如果已经有了二字状态 (a,b)，优先用二阶分布采样 c；
         * 2. 如果当前是句子的第二个字，优先用 BOS 条件分布；
         * 3. 否则回退到一阶分布。
         */
        if (state_edge != NULL && state_edge->tri_first != NULL) {
            tri_edge = choose_next_tri_list(state_edge->tri_first, &random_value);
            if (tri_edge != NULL) {
                used_tri = 1;
                tri_mode = 2;
            }
        } else if (length == 1 && bos_first[current] != NULL) {
            tri_edge = choose_next_tri_list(bos_first[current], &random_value);
            if (tri_edge != NULL) {
                used_tri = 1;
                tri_mode = 1;
            }
        }

        if (!used_tri) {
            edge = choose_next_edge(current, &random_value);
        }

        if (!used_tri && edge == NULL) {
            if (generation_verbose) {
                fprintf(stderr, "  no outgoing edge at %s, stop\n",
                        vertices[from].utf8);
            }
            break;
        }

        step++;

        if (used_tri) {
            const char *mode_label = (tri_mode == 1) ? "BOS" : "order 2";

            if (tri_edge->to == END_VERTEX) {
                if (generation_verbose) {
                    fprintf(stderr,
                            "  step %d (%s): %s -> END, prob=%.6f, u=%.6f\n",
                            step,
                            mode_label,
                            vertices[from].utf8,
                            tri_edge->pw,
                            random_value);
                }
                break;
            }

            current = tri_edge->to;
            memcpy(sentence + byte_length, vertices[current].utf8, 3u);
            byte_length += 3u;
            length++;

            if (generation_verbose) {
                fprintf(stderr,
                        "  step %d (%s): %s -> %s (U+%04lX), prob=%.6f, u=%.6f\n",
                        step,
                        mode_label,
                        vertices[from].utf8,
                        vertices[current].utf8,
                        index_to_codepoint(current),
                        tri_edge->pw,
                        random_value);
            }

            state_edge = find_edge(from, current);
        } else {
            if (edge->to == END_VERTEX) {
                if (generation_verbose) {
                    fprintf(stderr,
                            "  step %d (order 1): %s -> END, prob=%.6f, u=%.6f\n",
                            step,
                            vertices[from].utf8,
                            edge->pw,
                            random_value);
                }
                break;
            }

            current = edge->to;
            memcpy(sentence + byte_length, vertices[current].utf8, 3u);
            byte_length += 3u;
            length++;

            if (generation_verbose) {
                fprintf(stderr,
                        "  step %d (order 1): %s -> %s (U+%04lX), prob=%.6f, u=%.6f\n",
                        step,
                        vertices[from].utf8,
                        vertices[current].utf8,
                        index_to_codepoint(current),
                        edge->pw,
                        random_value);
            }

            state_edge = edge;
        }
    }

    if (generation_verbose && length >= max_len) {
        fprintf(stderr, "  max_len reached (%d), stop\n", max_len);
    }

    sentence[byte_length] = '\0';
    printf("%s\n", sentence);
    free(sentence);
}

void generate(int start_cp, int max_len)
{
    unsigned long prefix[1];

    prefix[0] = (unsigned long)start_cp;
    generate_from_prefix(prefix, 1, max_len);
}

int graph_print_most_likely_path(int start_cp, int end_cp)
{
    int start_old;
    int end_old;
    int start_new;
    int end_new;
    int head;
    int tail;
    int k;
    int i;
    double *dist = NULL;
    int *prev = NULL;
    unsigned char *visited = NULL;
    int *path = NULL;
    int path_len = 0;

    start_old = codepoint_to_index((unsigned long)start_cp);
    end_old = codepoint_to_index((unsigned long)end_cp);
    if (start_old < 0 || end_old < 0) {
        fprintf(stderr, "Invalid start or end codepoint.\n");
        return 0;
    }

    if (vertices[start_old].utf8[0] == '\0') {
        fprintf(stderr, "Start character U+%04lX is not in the graph.\n",
                (unsigned long)start_cp);
        return 0;
    }
    if (vertices[end_old].utf8[0] == '\0') {
        fprintf(stderr, "Target character U+%04lX is not in the graph.\n",
                (unsigned long)end_cp);
        return 0;
    }

    /*
     * 第一步：从起点 BFS，只沿指向真实顶点的边前进，跳过 END_VERTEX。
     * 同时把可达顶点按发现顺序编号为 0..k-1。
     */
    for (i = 0; i < (int)VERTEX_SLOTS; i++) {
        old_to_new[i] = -1;
    }

    head = 0;
    tail = 0;
    k = 0;

    old_to_new[start_old] = k;
    new_to_old[k] = start_old;
    k++;
    bfs_queue[tail++] = start_old;

    while (head < tail) {
        int original = bfs_queue[head++];
        const struct Edge *edge = vertices[original].first;

        while (edge != NULL) {
            if (edge->to != END_VERTEX) {
                int target_old = edge->to;

                if (old_to_new[target_old] == -1) {
                    old_to_new[target_old] = k;
                    new_to_old[k] = target_old;
                    k++;
                    bfs_queue[tail++] = target_old;
                }
            }
            edge = edge->next;
        }
    }

    if (old_to_new[end_old] == -1) {
        fprintf(stderr,
                "Target character U+%04lX is not reachable from start U+%04lX.\n",
                (unsigned long)end_cp, (unsigned long)start_cp);
        return 0;
    }

    start_new = old_to_new[start_old];
    end_new = old_to_new[end_old];

    /*
     * 第二步：只在压缩后的 k 个顶点上跑朴素 Dijkstra。
     * 每轮线性扫描 dist[] 找未访问的最小值，不使用堆。
     */
    dist = (double *)malloc((size_t)k * sizeof(*dist));
    prev = (int *)malloc((size_t)k * sizeof(*prev));
    visited = (unsigned char *)malloc((size_t)k * sizeof(*visited));
    if (dist == NULL || prev == NULL || visited == NULL) {
        fprintf(stderr, "Not enough memory for Dijkstra.\n");
        free(dist);
        free(prev);
        free(visited);
        return 0;
    }

    for (i = 0; i < k; i++) {
        dist[i] = INFINITY;
        prev[i] = -1;
        visited[i] = 0;
    }
    dist[start_new] = 0.0;

    for (i = 0; i < k; i++) {
        int u = -1;
        double best = INFINITY;
        int j;

        for (j = 0; j < k; j++) {
            if (!visited[j] && dist[j] < best) {
                best = dist[j];
                u = j;
            }
        }

        if (u == -1) {
            break;
        }

        visited[u] = 1;
        if (u == end_new) {
            break;
        }

        {
            int original = new_to_old[u];
            const struct Edge *edge = vertices[original].first;

            while (edge != NULL) {
                if (edge->to != END_VERTEX) {
                    int v_new = old_to_new[edge->to];

                    if (v_new >= 0 && !visited[v_new] &&
                        edge->prob > 0.0) {
                        double weight = -log(edge->prob);
                        double candidate = dist[u] + weight;

                        if (candidate < dist[v_new]) {
                            dist[v_new] = candidate;
                            prev[v_new] = u;
                        }
                    }
                }
                edge = edge->next;
            }
        }
    }

    if (!visited[end_new] || dist[end_new] == INFINITY) {
        fprintf(stderr,
                "Target character U+%04lX is not reachable from start U+%04lX.\n",
                (unsigned long)end_cp, (unsigned long)start_cp);
        free(dist);
        free(prev);
        free(visited);
        return 0;
    }

    path = (int *)malloc((size_t)k * sizeof(*path));
    if (path == NULL) {
        fprintf(stderr, "Not enough memory for path reconstruction.\n");
        free(dist);
        free(prev);
        free(visited);
        return 0;
    }

    /*
     * 沿 prev 反向回溯到起点；循环次数最多为 k，
     * 防止任何异常情况下出现死循环。
     */
    {
        int v = end_new;

        while (v != -1 && path_len < k) {
            path[path_len++] = v;
            v = prev[v];
        }

        if (v != -1 || path_len == 0 ||
            path[path_len - 1] != start_new) {
            fprintf(stderr, "Internal error while reconstructing path.\n");
            free(dist);
            free(prev);
            free(visited);
            free(path);
            return 0;
        }
    }

    printf("Path        : ");
    for (i = path_len - 1; i >= 0; i--) {
        int original = new_to_old[path[i]];
        printf("%s", vertices[original].utf8);
    }
    printf("\n");
    printf("Cost        : %.10f\n", dist[end_new]);
    printf("Probability : %.12g\n", exp(-dist[end_new]));

    free(dist);
    free(prev);
    free(visited);
    free(path);
    return 1;
}

void graph_print_vertex_probabilities(int index)
{
    const struct Edge *edge;
    double sum = 0.0;

    if (index < 0 || index >= (int)VERTEX_SLOTS ||
        vertices[index].utf8[0] == '\0') {
        printf("Vertex index %d is not present in the graph.\n", index);
        return;
    }

    printf("\nVertex %s (U+%04lX): out_total=%ld, dead_end=%s\n",
           vertices[index].utf8,
           index_to_codepoint(index),
           vertices[index].out_total,
           dead_end[index] ? "yes" : "no");

    edge = vertices[index].first;
    if (edge == NULL) {
        printf("  (no outgoing edges)\n");
        return;
    }

    while (edge != NULL) {
        if (edge->to == END_VERTEX) {
            printf("  -> END                  freq=%ld prob=%.6f\n",
                   edge->freq, edge->prob);
        } else {
            printf("  -> %s (U+%04lX) freq=%ld prob=%.6f\n",
                   vertices[edge->to].utf8,
                   index_to_codepoint(edge->to),
                   edge->freq, edge->prob);
        }
        sum += edge->prob;
        edge = edge->next;
    }

    printf("  probability sum = %.12f\n", sum);
}

int graph_get_vertex_count(void)
{
    return vertex_count;
}

long graph_get_edge_count(void)
{
    return edge_count;
}

long graph_get_character_edge_count(void)
{
    return character_edge_count;
}

long graph_get_end_edge_count(void)
{
    return end_edge_count;
}

long graph_get_transition_total(void)
{
    return transition_total;
}

long graph_get_trigram_edge_count(void)
{
    return tri_edge_count;
}

long graph_get_trigram_transition_total(void)
{
    return tri_transition_total;
}

int graph_get_dead_end_count(void)
{
    return dead_end_count;
}

struct Vertex *graph_get_vertices(void)
{
    return vertices;
}
