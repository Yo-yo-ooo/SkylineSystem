//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
#pragma once
#ifndef _STDIO_H_
#define _STDIO_H_

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

#define O_RDONLY    0x0000
#define O_WRONLY    0x0001
#define O_RDWR      0x0002
#define O_CREAT     0x0040
#define O_TRUNC     0x0200
#define O_APPEND    0x0400

#define SEEK_SET    0
#define SEEK_CUR    1
#define SEEK_END    2

#define DEFAULT_BUF_SIZE 4096

/* ISO C 标准缓冲区大小 (Lua lauxlib.c 的 LoadF 直接用它开栈缓冲) */
#ifndef BUFSIZ
#define BUFSIZ 8192
#endif

#define EOF (-1)   /* end-of-file / input-failure sentinel */

typedef struct {
    int32_t fd;            // 内核文件句柄
    uint64_t file_size;    // 文件总大小
    uint64_t offset;       // 用户态维护的逻辑偏移量
    
    // 动态缓冲 I/O 专用字段
    uint8_t* buffer;       // 动态分配的缓冲区指针
    size_t buf_capacity;   // 缓冲区容量
    size_t buf_pos;        // 缓冲区当前读取游标
    size_t buf_size;       // 缓冲区中当前实际有效的数据量
    volatile uint8_t lock;

    /* ---- ISO C 流状态 (Lua lauxlib/ldblib 需要 feof/ferror/ungetc) ---- */
    int eof;               // EOF 指示器 (feof)
    int error;             // 错误指示器 (ferror)
    int ungot;             // ungetc 单字符回退槽, -1 = 空
    int kind;              // 流类型, 见下面的 SKY_FILE_KIND_*
} FILE;

/* stream->kind 取值 */
#define SKY_FILE_KIND_FILE    0   /* 普通文件 (fd 有效, 走 sys_* ) */
#define SKY_FILE_KIND_CONSOLE 1   /* stdout/stderr: 写 console_stdout_write() */
#define SKY_FILE_KIND_STDIN   2   /* stdin: 无内核输入源, 读即 EOF */


int fclose(FILE *stream);
size_t fsize(FILE *stream);
FILE *fopen(const char * __restrict__ filename, const char * __restrict__ mode);
size_t fread(void * __restrict__ ptr, size_t size, size_t nmemb, FILE * __restrict__ stream);
int fseek(FILE * __restrict__ stream, long offset, int whence);
long ftell(FILE * __restrict__ stream);

/* ---- ISO C 标准流 (Lua: lbaselib print -> stdout, lauxlib panic -> stderr) ---- */
extern FILE *stdin;
extern FILE *stdout;
extern FILE *stderr;

/* ---- ISO C 标准 I/O (lib/stdc/stdio.c; printf 家族在 outfb/printf.c) ---- */
size_t fwrite(const void * __restrict__ ptr, size_t size, size_t nmemb, FILE * __restrict__ stream);
int fflush(FILE *stream);
int feof(FILE *stream);
int ferror(FILE *stream);
void clearerr(FILE *stream);
int fgetc(FILE *stream);
int getc(FILE *stream);
int ungetc(int c, FILE *stream);
int fputc(int c, FILE *stream);
int putc(int c, FILE *stream);
int putchar(int c);
int fputs(const char * __restrict__ str, FILE * __restrict__ stream);
char *fgets(char * __restrict__ str, int count, FILE * __restrict__ stream);
FILE *freopen(const char * __restrict__ filename, const char * __restrict__ mode,
              FILE * __restrict__ stream);
void rewind(FILE *stream);


/**
 * Tiny printf implementation
 * You have to implement _putchar if you use printf()
 * To avoid conflicts with the regular printf() API it is overridden by macro defines
 * and internal underscore-appended functions like printf_() are used
 * \param format A string that specifies the format of the output
 * \return The number of characters that are written into the array, not counting the terminating null character
 */
#define printf printf_
int32_t printf_(const char* format, ...);
#define _printf printf_

/**
 * scanf / sscanf — share one full-featured core parser.
 * scanf reads the shared keyboard event ring through a canonical line
 * discipline (typed input is echoed into the console, Backspace edits, Enter
 * submits the line); sscanf parses a NUL-terminated string.
 *
 * Conversions: %d %i %u %x %X %o %f %e %g %a %F %E %G %A %c %s %p %n %[ %%
 * with field width, assignment-suppression (*) and length modifiers
 * hh h l ll L j z t.
 * \return number of input items successfully assigned, or EOF.
 */
#define scanf  scanf_
#define sscanf sscanf_
int32_t scanf_(const char* format, ...);
int32_t sscanf_(const char* str, const char* format, ...);

/* internal: raw write into the shared console terminal (input echo) */
void console_stdout_write(const char* s, size_t n);

/**
 * Tiny sprintf implementation
 * Due to security reasons (buffer overflow) YOU SHOULD CONSIDER USING (V)SNPRINTF INSTEAD!
 * \param buffer A pointer to the buffer where to store the formatted string. MUST be big enough to store the output!
 * \param format A string that specifies the format of the output
 * \return The number of characters that are WRITTEN into the buffer, not counting the terminating null character
 */
#define sprintf sprintf_
int32_t sprintf_(char* buffer, const char* format, ...);

/* 与内核 kprintf.h 同一处修正: 日志宏必须展开成**单条语句**。
   原来是 `printf_(前缀);printf_("\n")` 两条, 任何没加花括号的
   if / else / for / while 只会受控于第一条, 于是条件不成立时也会在
   终端里吐一个空行。包进 do { } while (0) 后语义与直觉一致。 */
#define ppokln(...)   do { printf_("[\033[38;2;0;255;0m OK \033[0m] " __VA_ARGS__); printf_("\n"); } while (0)
#define pinfoln(...)  do { printf_("[\033[38;2;0;255;255mINFO\033[0m] " __VA_ARGS__); printf_("\n"); } while (0)
#define pwarnln(...)  do { printf_("[\033[38;2;255;255;0mWARN\033[0m] " __VA_ARGS__); printf_("\n"); } while (0)
#define perrorln(...) do { printf_("[\033[38;2;255;0;0mKERR\033[0m] " __VA_ARGS__); printf_("\n"); } while (0)

#define ppok(...) printf_("[\033[38;2;0;255;0m OK \033[0m] " __VA_ARGS__)
#define pinfo(...) printf_("[\033[38;2;0;255;255mINFO\033[0m] " __VA_ARGS__)
#define pwarn(...) printf_("[\033[38;2;255;255;0mWARN\033[0m] " __VA_ARGS__)
#define perror(...) printf_("[\033[38;2;255;0;0mKERR\033[0m] " __VA_ARGS__)

/**
 * Tiny snprintf/vsnprintf implementation
 * \param buffer A pointer to the buffer where to store the formatted string
 * \param count The maximum number of characters to store in the buffer, including a terminating null character
 * \param format A string that specifies the format of the output
 * \param va A value identifying a variable arguments list
 * \return The number of characters that COULD have been written into the buffer, not counting the terminating
 *         null character. A value equal or larger than count indicates truncation. Only when the returned value
 *         is non-negative and less than count, the string has been completely written.
 */
#define snprintf  snprintf_
#define vsnprintf vsnprintf_
int32_t  snprintf_(char* buffer, size_t count, const char* format, ...);
int32_t vsnprintf_(char* buffer, size_t count, const char* format, va_list va);


/**
 * Tiny vprintf implementation
 * \param format A string that specifies the format of the output
 * \param va A value identifying a variable arguments list
 * \return The number of characters that are WRITTEN into the buffer, not counting the terminating null character
 */
#define vprintf vprintf_
int32_t vprintf_(const char* format, va_list va);

/**
 * 标准 fprintf/vfprintf (lib/stdc/stdio.c): 先用 vsnprintf_ 格式化, 再
 * fwrite 到对应流。stdout/stderr 走控制台, 普通文件走 sys_fwrite。
 * \return 实际写出的字符数; 出错返回负数。
 */
int fprintf(FILE* stream, const char* format, ...);
int vfprintf(FILE* stream, const char* format, va_list va);


/**
 * printf with output function
 * You may use this as dynamic alternative to printf() with its fixed _putchar() output
 * \param out An output function which takes one character and an argument pointer
 * \param arg An argument pointer for user data passed to output function
 * \param format A string that specifies the format of the output
 * \return The number of characters that are sent to the output function, not counting the terminating null character
 */
int32_t fctprintf(void (*out)(char character, void* arg), void* arg, const char* format, ...);

#ifdef __cplusplus
}
#endif

#endif