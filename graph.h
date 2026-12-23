#ifndef GRAPH_H
#define GRAPH_H

/*
 * 字符级加权有向图。
 *
 * 顶点用汉字在 U+4E00~U+9FFF 中的码点直接定址：
 *     下标 = 码点 - CJK_FIRST
 * 共 20992 个汉字槽位。
 *
 * 另外把中文逗号 U+FF0C 当作普通顶点，放在下标 20992
 * （COMMA_INDEX）的位置；不做字符串查找，不用哈希表。
 */
#define CJK_FIRST 0x4E00UL
#define CJK_LAST  0x9FFFUL
#define CJK_COUNT (CJK_LAST - CJK_FIRST + 1UL)

#define COMMA_CODEPOINT 0xFF0CUL
#define COMMA_INDEX ((int)CJK_COUNT)
#define VERTEX_SLOTS (CJK_COUNT + 1UL)

/*
 * 句子结束标记。它不是一个真实顶点，不占用 vertices[] 的下标，
 * 只作为特殊边的 to 值出现：edge->to == END_VERTEX。
 */
#define END_VERTEX (-1)

/*
 * 二阶模型的三元组边：在某个二字状态 (a,b) 后面再接一个字 c。
 * to == END_VERTEX 表示在两字状态后结束句子。
 */
struct TriEdge {
    int to;
    long freq;
    double prob;
    double pw;
    struct TriEdge *next;
};

/*
 * 一条有向边：to 是目标顶点下标；
 * to == END_VERTEX 时表示指向句子结束标记。
 */
struct Edge {
    int to;
    long freq;
    double prob; /* normalize() 之后得到：freq / 起点的 out_total */
    double pw;   /* 温度调整后的采样概率；prob 保留为原始概率 */
    struct TriEdge *tri_first; /* 二阶模型：这条边后面的下一个字分布 */
    struct Edge *next;
};

/*
 * 顶点：
 *   utf8     保存这个字符（汉字或逗号）对应的 3 字节 UTF-8，便于打印；
 *   out_total 所有出边频次之和（包括指向 END_VERTEX 的结束边）；
 *   first    出边链表表头。
 */
struct Vertex {
    char utf8[4];
    long out_total;
    struct Edge *first;
};

/* 读取 path 指定的 corpus 文件建图；成功返回 1，失败返回 0 */
int graph_build_from_corpus(const char *path);

/* 释放所有边结点，并把顶点表恢复为空表 */
void graph_free(void);

/* 计算每条边的 prob = freq / 该边起点的 out_total */
void normalize(void);

/*
 * 按温度 alpha 计算采样概率：
 *     pw = prob^alpha / sum(prob^alpha)
 * 同时处理一阶 Edge 和二阶 TriEdge，只修改 pw，
 * 不破坏原始 prob。
 * alpha 必须大于 0。
 */
void graph_apply_temperature(double alpha);

/*
 * 打印：
 *   - 顶点数、字符边数、结束边数、总边数、转移总次数；
 *   - 二阶三元组边数、三元组转移总次数；
 *   - BOS 边数、BOS 转移总次数；
 *   - 字符出度最大值及对应字符；
 *   - 字符出度为 0 的死胡同顶点数；
 *   - 平均每顶点字符出边数。
 */
void graph_print_stats(void);

/* 查询某个顶点是否为死胡同；index 是顶点表下标（含 COMMA_INDEX） */
int graph_is_dead_end(int index);

/* 查询某个汉字/中文逗号码点是否在图中出现过 */
int graph_contains_codepoint(unsigned long cp);

/*
 * 打印一个顶点所有出边的频次、概率及概率和，
 * 用于手工核对“概率和是否为 1”。
 */
void graph_print_vertex_probabilities(int index);

/* 设置 generate() 是否打印每一步的抽样信息（-v 参数） */
void graph_set_generation_verbose(int enabled);

/*
 * 从 start_cp 对应的字符（汉字或中文逗号）出发生成一句，
 * 最多 max_len 个字符（包含起始字符）。
 * 第二个字优先用 BOS 条件分布 P(第二字 | BOS, 第一字)；
 * 如果 BOS 分布不存在则回退到一阶分布。
 * 从第三个字开始用二阶分布 P(下一个字 | 前两个字)。
 * 遇到 END_VERTEX、死胡同或达到 max_len 时停止。
 * 生成结果打印到 stdout；-v 的调试信息打印到 stderr。
 */
void generate(int start_cp, int max_len);

/*
 * 从多字前缀 prefix_cps[0..prefix_len-1] 出发续写，
 * 最多 max_len 个字符（包含前缀本身）。
 * 前缀原样输出，不参与抽样；从最后一个字之后开始预测：
 *   - 前缀长度 >= 2：优先用二阶分布 P(下一个字 | 前两个字)，
 *     当前缀最后两个字没有对应边时回退到最后一个字的一阶分布；
 *   - 前缀长度为 1：沿用 BOS 分布，其次一阶分布。
 * 之后每一步优先用二阶分布，二阶不存在时回退一阶。
 * 前缀中有任何字符不在图中会报错并返回，不输出句子。
 * 生成结果打印到 stdout；-v 的调试信息打印到 stderr。
 */
void generate_from_prefix(const unsigned long *prefix_cps,
                          int prefix_len, int max_len);

/*
 * 求 start_cp 到 end_cp 的最可能路径：
 *   - 边代价 w = -log(prob)，路径代价为各边代价之和；
 *   - 先用 BFS 收集起点可达的顶点并压缩编号；
 *   - 再在压缩后的 k 个顶点上用朴素 Dijkstra（线性找最小值）。
 * 成功返回 1，并把字序列、总代价、联合概率打印到 stdout；
 * 失败或终点不可达返回 0，并把原因打印到 stderr。
 */
int graph_print_most_likely_path(int start_cp, int end_cp);

/* 供后续图算法模块访问图数据 */
int graph_get_vertex_count(void);
long graph_get_edge_count(void);
long graph_get_character_edge_count(void);
long graph_get_end_edge_count(void);
long graph_get_transition_total(void);
long graph_get_trigram_edge_count(void);
long graph_get_trigram_transition_total(void);
int graph_get_dead_end_count(void);
struct Vertex *graph_get_vertices(void);

#endif
