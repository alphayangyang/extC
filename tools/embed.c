/* 把一个文件变成 C 字节数组。
 *
 * 用法: embed <输入文件> <输出的 .c> <符号名>
 *       embed --lines <输入文件> <输出的 .inc>  （经典 GC 的逐行字符串表）
 *
 * 生成：
 *   const unsigned char <符号名>[] = { 0x73, 0x74, ... };
 *   const unsigned long <符号名>_len = 1234;
 *
 * 为什么用 C 写而不是 python：
 *   ① 这个项目的工具也应该是 C（这是 C 程设作业）
 *   ② 不引入任何解释器依赖 —— make 只要有一个 C 编译器就够
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The classic GC emitter filters complete preprocessor lines by tier.
 * Keep one independently addressable literal per original line, including
 * blank lines and backslash continuations. See tools/source_split.py. */
static void emitLines(FILE *out, const unsigned char *buf, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (!i || buf[i - 1] == '\n') fputs("    \"", out);
        switch (buf[i]) {
        case '\n': fputs("\\n\",\n", out); break;
        case '\t': fputs("\\t", out); break;
        case '"': fputs("\\\"", out); break;
        case '\\': fputs("\\\\", out); break;
        default: fputc(buf[i], out); break;
        }
    }
}

static void emitBytes(FILE *out, const char *inPath, const char *sym, const unsigned char *buf, size_t n) {
    fprintf(out, "/* 自动生成 —— 请勿手工编辑。源文件：%s */\n", inPath);
    fprintf(out, "const unsigned char %s[] = {\n", sym);
    for (size_t i = 0; i < n; i++) {
        if (i % 16 == 0) fputs("    ", out);
        fprintf(out, "0x%02x,", buf[i]);
        if (i % 16 == 15 || i + 1 == n) fputc('\n', out);
        else fputc(' ', out);
    }
    fputs("};\n", out);
    fprintf(out, "const unsigned long %s_len = %luUL;\n", sym, (unsigned long)n);
}

int main(int argc, char **argv) {
    int append = argc == 5 && !strcmp(argv[4], "--append") && strcmp(argv[1], "--lines");
    if (argc != 4 && !append) {
        fprintf(stderr, "usage: %s <input> <output.c> <symbol> [--append] | %s --lines <input> <output.inc>\n", argv[0], argv[0]);
        return 2;
    }
    int lines = strcmp(argv[1], "--lines") == 0;
    const char *inPath  = argv[1 + lines];
    const char *outPath = argv[2 + lines];
    const char *sym     = argv[3];

    FILE *in = fopen(inPath, "rb");
    if (!in) {
        fprintf(stderr, "embed: cannot read `%s`\n", inPath);
        return 1;
    }
    if (fseek(in, 0, SEEK_END) != 0) { fclose(in); return 1; }
    long n = ftell(in);
    if (n < 0) { fclose(in); return 1; }
    rewind(in);

    unsigned char *buf = (unsigned char *)malloc((size_t)n ? (size_t)n : 1);
    if (!buf) {
        fclose(in);
        fprintf(stderr, "embed: out of memory\n");
        return 1;
    }
    size_t rd = fread(buf, 1, (size_t)n, in);
    if (fclose(in) != 0 || rd != (size_t)n || (lines && (!rd || buf[rd - 1] != '\n' ||
        memchr(buf, '\r', rd) || memchr(buf, 0, rd)))) {
        free(buf);
        fprintf(stderr, "embed: incomplete read or invalid line endings in `%s`\n", inPath);
        return 1;
    }
    FILE *out = fopen(outPath, append ? "ab" : "wb");
    if (!out) {
        free(buf);
        fprintf(stderr, "embed: cannot write `%s`\n", outPath);
        return 1;
    }

    if (lines) emitLines(out, buf, rd);
    else emitBytes(out, inPath, sym, buf, rd);
    free(buf);
    int failed = ferror(out);
    if (fclose(out) != 0 || failed) {
        fprintf(stderr, "embed: failed writing `%s`\n", outPath);
        return 1;
    }
    return 0;
}
