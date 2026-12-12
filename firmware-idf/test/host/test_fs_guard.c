// Хост-тест завершения записи на SPIFFS (main/fs_guard.h): порядок ступеней, ровно один fclose, первая ошибка сохраняется.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include "fs_guard.h"

static int fails = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } else { printf("ok: %s\n", msg); } } while (0)

int __real_fflush(FILE *f);
int __real_fsync(int fd);
int __real_fclose(FILE *f);

/* настройка отказов: rc != 0 — вызов возвращает -1 с указанным errno; счётчики вызовов */
static int FL_RC, FL_ERR, SY_RC, SY_ERR, CL_RC, CL_ERR;
static int N_FL, N_SY, N_CL;

int __wrap_fflush(FILE *f)
{
    N_FL++;
    int r = __real_fflush(f);
    if (FL_RC) { errno = FL_ERR; return -1; }
    return r;
}

int __wrap_fsync(int fd)
{
    N_SY++;
    if (SY_RC) { errno = SY_ERR; return -1; }
    return __real_fsync(fd);
}

/* настоящий fclose выполняется всегда (поток освобождается); результат подменяется: CL_RC != 0 — отказ, иначе 0
   (так ведёт себя picolibc, когда запись потеряна, а fclose сообщает успех) */
int __wrap_fclose(FILE *f)
{
    N_CL++;
    __real_fclose(f);
    if (CL_RC) { errno = CL_ERR; return -1; }
    return 0;
}

static void reset(void)
{
    FL_RC = FL_ERR = SY_RC = SY_ERR = CL_RC = CL_ERR = 0;
    N_FL = N_SY = N_CL = 0;
}

/* чистая запись: все ступени прошли без ошибок */
static void t_ok(void)
{
    reset();
    FILE *f = tmpfile();
    fputs("x\n", f);
    int r = fsg_close_write(f);
    CHECK(r == 0, "чистая запись: подтверждена");
    CHECK(N_FL == 1 && N_SY == 1 && N_CL == 1, "чистая запись: по одному вызову каждой ступени");
}

/* отказ fsync: запись не подтверждена, хотя fclose вернул 0 */
static void t_fsync_fails(void)
{
    reset();
    SY_RC = 1;
    SY_ERR = EIO;
    FILE *f = tmpfile();
    fputs("x\n", f);
    int r = fsg_close_write(f);
    CHECK(r == -1 && errno == EIO, "отказ fsync: запись не подтверждена, хотя fclose вернул 0");
    CHECK(N_CL == 1, "дескриптор возвращён: fclose вызван ровно один раз");
}

/* все три ступени падают: первая ошибка (fflush) должна сохраниться */
static void t_first_error_kept(void)
{
    reset();
    FL_RC = 1; FL_ERR = ENOSPC;
    SY_RC = 1; SY_ERR = EIO;
    CL_RC = 1; CL_ERR = EBADF;
    FILE *f = tmpfile();
    fputs("x\n", f);
    int r = fsg_close_write(f);
    CHECK(r == -1 && errno == ENOSPC, "первая ошибка сохранена");
    CHECK(N_FL == 1 && N_SY == 1 && N_CL == 1, "ошибка на ступени не прерывает остальные");
}

/* отказ fclose: запись не подтверждена */
static void t_fclose_fails(void)
{
    reset();
    CL_RC = 1;
    CL_ERR = EIO;
    FILE *f = tmpfile();
    fputs("x\n", f);
    int r = fsg_close_write(f);
    CHECK(r == -1 && errno == EIO, "отказ fclose: запись не подтверждена");
    CHECK(N_CL == 1, "fclose вызван ровно один раз");
}

/* у потока уже выставлен флаг ошибки до вызова */
static void t_ferror_preset(void)
{
    reset();
    FILE *f = fopen("/dev/null", "r");
    setvbuf(f, NULL, _IONBF, 0);
    fputc('a', f); /* запись в поток только для чтения выставляет флаг ошибки */
    CHECK(ferror(f), "предусловие: у потока выставлена ошибка");
    int r = fsg_close_write(f);
    CHECK(r == -1 && errno == EIO, "ошибка потока: запись не подтверждена, поток закрыт один раз");
    CHECK(N_CL == 1, "fclose вызван ровно один раз");
}

/* NULL-указатель: немедленный отказ, ни одной ступени не выполнено */
static void t_null(void)
{
    reset();
    errno = 0;
    int r = fsg_close_write(NULL);
    CHECK(r == -1 && errno == EINVAL, "NULL: возвращает -1 с EINVAL");
    CHECK(N_CL == 0, "NULL: fclose не вызывается");
}

/* определение пустого блока: все байты равны 0xFF */
static void t_blank(void)
{
    reset();
    uint8_t b[64];
    memset(b, 0xFF, sizeof(b));
    CHECK(fsg_blank(b, sizeof(b)), "блок из 0xFF: пустой");
    b[63] = 0x7F;
    CHECK(!fsg_blank(b, sizeof(b)), "один не-0xFF байт: не пустой");
    CHECK(fsg_blank(b, 0), "пустой блок");
    b[0] = 0x00;
    CHECK(!fsg_blank(b, 1), "один нулевой байт: не пустой");
}

int main(void)
{
    t_ok();
    t_fsync_fails();
    t_first_error_kept();
    t_fclose_fails();
    t_ferror_preset();
    t_null();
    t_blank();
    printf("test_fs_guard: %d fail(s)\n", fails);
    return fails;
}
