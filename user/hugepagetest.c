#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/riscv.h"
#include "kernel/fcntl.h"
#include "user/user.h"
#ifdef HUGEPAGE_TEST
#include "kernel/hugetest.h"
#endif

#define H SUPERPGSIZE
#define P PGSIZE
static char *initial;
static char *testname;
static uint seed = 0x13579bdf;
static int step;

// Любая ошибка завершает тестовый процесс ненулевым статусом. Внешний
// процесс проверяет и pid, и статус wait; успех ребёнка не маскирует ошибку.
static void
check(int ok, char *what)
{
  if (!ok) {
    printf("hugepagetest: FAIL %s: %s (seed=%x step=%d)\n", testname, what,
           seed, step);
    exit(1);
  }
}

// Возвращает текущий break и явно проверяет отказ, включая отрицательный n.
static char *
resize(int n)
{
  char *p = sbrk(n);
  check(p != SBRK_ERROR, "sbrk");
  return p;
}

// Подготовка выровненного начала кучи. Заполнение до него делается обычным
// eager sbrk; это не часть проверяемого большого диапазона.
static char *
aligned(void)
{
  uint64 now = (uint64)sbrk(0);
  resize(SUPERPGROUNDUP(now) - now);
  return sbrk(0);
}

// pgpte возвращает сам лист: все 512 адресов большого листа имеют один PTE.
// Проверяем каждый кусок, выравнивание PA и точные права без executable.
static void
big(char *p)
{
  uint64 pte = pgpte(p);
  check(pte && PTE2PA(pte) % H == 0, "big PA alignment");
  check((pte & (PTE_V | PTE_R | PTE_W | PTE_X | PTE_U)) ==
          (PTE_V | PTE_R | PTE_W | PTE_U),
        "big permissions");
  for (int i = 0; i < H / P; i++)
    check(pgpte(p + i * P) == pte, "all 512 parts share level-1 leaf");
}

// Отличаем обычную страницу от листа уровня 1 по соседней 4-КБ части.
static void
small(char *p)
{
  check(pgpte(p) != 0, "small present");
  uint64 base = SUPERPGROUNDDOWN((uint64)p);
  char *other = (char *)(base + (((uint64)p - base + P) % H));
  check(pgpte(p) != pgpte(other), "expected level-0 leaf");
}

// Полный паспорт: байт зависит и от номера части, и от смещения внутри неё.
// Проверяются все 2 МБ, включая последний байт, а не только начало региона.
static uchar
passport(uint64 off)
{
  return (uchar)(((off / P) * 37) ^ (off * 13) ^ (off >> 8) ^ 0x5b);
}

static void
paint(char *p, uint64 n)
{
  for (uint64 i = 0; i < n; i++)
    p[i] = passport(i);
}

static void
verify(char *p, uint64 n)
{
  for (uint64 i = 0; i < n; i++)
    check((uchar)p[i] == passport(i), "page passport / aliases");
}

static void
zero(char *p, uint64 n)
{
  for (uint64 i = 0; i < n; i++)
    check(p[i] == 0, "new memory must be zero");
}

static void
joined(int pid)
{
  int status = -99;
  check(pid > 0 && wait(&status) == pid && status == 0, "child/wait status");
}

// Таблица геометрий: короткий рост, ровно 2 МБ, невыравненный диапазон
// без целого чанка, с одним, с несколькими чанками и обоими обычными краями.
static void
selection(void)
{
  struct {
    int offset, len;
  } cases[] = {{0, P * 3},         {0, H},         {P, H}, {P, 2 * H},
               {P, 4 * H + 2 * P}, {3, 3 * H + 17}};
  char *base = aligned();
  for (int c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
    step = c;
    resize(cases[c].offset);
    char *start = sbrk(0);
    resize(cases[c].len);
    char *end = sbrk(0);
    for (char *a = (char *)PGROUNDDOWN((uint64)start); a < end;) {
      if (a >= start && (uint64)a % H == 0 && end - a >= H) {
        big(a);
        a += H;
      } else {
        small(a);
        a += P;
      }
    }
    zero(start, end - start);
    check(pgpte((void *)PGROUNDUP((uint64)end)) == 0,
          "no mapping beyond rounded request");
    resize(base - end);
  }
  check(pgpte((void *)~0UL) == 0, "invalid pgpte");
}

// Паспорт сохраняется при fork и demotion, память двух процессов независима.
static void
copy_and_demote(void)
{
  char *p = aligned();
  resize(2 * H);
  big(p);
  big(p + H);
  paint(p, 2 * H);
  int gate[2];
  check(pipe(gate) == 0, "fork independence pipe");
  int pid = fork();
  check(pid >= 0, "fork whole");
  if (pid == 0) {
    big(p);
    big(p + H);
    close(gate[1]);
    char token;
    check(read(gate[0], &token, 1) == 1, "parent modification completed");
    close(gate[0]);
    // Pipe устанавливает порядок: родитель уже изменил свою память,
    // а ребёнок по-прежнему обязан видеть исходный полный паспорт.
    verify(p, 2 * H);
    for (int i = 0; i < 2 * H / P; i++) {
      p[i * P] ^= 0x7f;
      p[(i + 1) * P - 1] ^= 0x31;
    }
    exit(0);
  }
  close(gate[0]);
  p[0] ^= 0x27;
  check(write(gate[1], "G", 1) == 1, "release child after parent write");
  close(gate[1]);
  joined(pid);
  check((uchar)p[0] == (uchar)(passport(0) ^ 0x27),
        "child cannot change parent write");
  p[0] = passport(0);
  verify(p, 2 * H);
  resize(-P);
  big(p);
  small(p + H);
  verify(p, 2 * H - P);
  check(pgpte(p + 2 * H - P) == 0, "demotion removes tail");
  pid = fork();
  check(pid >= 0, "fork split");
  if (pid == 0) {
    small(p + H);
    verify(p, 2 * H - P);
    p[H] ^= 5;
    exit(0);
  }
  joined(pid);
  verify(p, 2 * H - P);
}

// Pipe использует copyin/copyout; короткие буферы не могут заблокироваться
// из-за ёмкости pipe. Проверяем границы 4 КБ и 2 МБ, включая обычные края.
static void
kernel_io(void)
{
  char *base = aligned();
  resize(P);
  resize(3 * H);
  char *large = base + H;
  big(large);
  int fd[2];
  check(pipe(fd) == 0, "pipe");
  int offsets[] = {-32, P - 32, H - 32, 2 * H - 32};
  for (int k = 0; k < 4; k++) {
    char *buf = large + offsets[k];
    paint(buf, 96);
    check(write(fd[1], buf, 96) == 96, "write from mixed pages");
    memset(buf, 0, 96);
    check(read(fd[0], buf, 96) == 96, "read into mixed pages");
    verify(buf, 96);
  }
  // Имя пересекает границу большого листа; mkdir вызывает copyinstr.
  char *name = large + H - 3;
  strcpy(name, "hpdir");
  check(mkdir(name) == 0 && unlink(name) == 0, "copyinstr across 2M");
  name = large + P - 3;
  strcpy(name, "hpdir");
  check(mkdir(name) == 0 && unlink(name) == 0, "copyinstr across 4K");
  char *guard = 0;
  for (char *a = 0; a < initial; a += P)
    if (pgpte(a) && !(pgpte(a) & PTE_U))
      guard = a;
  check(guard != 0, "guard exists");
  check(write(fd[1], guard, 1) == -1, "copyin guard denied");
  check(write(fd[1], "x", 1) == 1, "prepare read-only test");
  check(read(fd[0], (void *)kernel_io, 1) == -1, "copyout text denied");
  // Неудачный read может не потребить байт; новый pipe исключает зависимость.
  close(fd[0]);
  close(fd[1]);
  check(pipe(fd) == 0 && write(fd[1], "x", 1) == 1, "guard pipe");
  check(read(fd[0], guard, 1) == -1, "copyout guard denied");
  close(fd[0]);
  close(fd[1]);
}

// Одна неполная последняя 4-КБ страница сохраняется целиком. Demotion нужен
// только при удалении хотя бы одной страницы из середины большого листа.
static void
shrinking(void)
{
  char *p = aligned();
  resize(3 * H);
  paint(p, 3 * H);
  uint64 before = pgpte(p + 2 * H);
  resize(-1);
  check(pgpte(p + 2 * H) == before, "no unnecessary demotion");
  big(p + 2 * H);
  // sz на байт меньше конца листа, но последняя 4-КБ страница сохранена.
  // fork должен копировать её, не принимать округлённый хвост за ошибку.
  int bytepid = fork();
  check(bytepid >= 0, "fork after byte shrink");
  if (!bytepid) {
    big(p + 2 * H);
    verify(p, 3 * H - 1);
    exit(0);
  }
  joined(bytepid);
  resize(1);
  resize(-2 * H);
  big(p);
  check(pgpte(p + H) == 0, "shrink at boundary");
  verify(p, H);
  resize(-P);
  small(p);
  verify(p, H - P);
  check(pgpte(p + H - P) == 0, "freed rounded page");
  // Действительный доступ за округлённой границей обязан убить ребёнка.
  int pid = fork();
  check(pid >= 0, "fork access probe");
  if (!pid) {
    volatile char value = p[H - P];
    (void)value;
    exit(0);
  }
  int status = 0;
  check(wait(&status) == pid && status == -1, "freed page inaccessible");
  check(sbrk(-2147483647 - 1) == SBRK_ERROR, "INT_MIN cannot underflow");
  check(sbrk(-(int)((uint64)sbrk(0) + 1)) == SBRK_ERROR, "below zero rejected");
  // Удаление text/stack до нуля успешно, но возврат в удалённый код вызывает
  // instruction fault. Ребёнок не может вызвать exit после успешного shrink.
  pid = fork();
  check(pid >= 0, "fork zero probe");
  if (!pid) {
    sbrk(-(int)(uint64)sbrk(0));
    exit(7);
  }
  check(wait(&status) == pid && status == -1, "shrink to zero accepted");
}

// Lazy-дырки не заполняются fork и не принимаются за промежуточные таблицы.
static void
mixed_lazy(void)
{
  char *p = aligned();
  check(sbrklazy(H) == p, "lazy growth");
  check(pgpte(p) == 0 && pgpte(p + P) == 0, "lazy absent");
  p[0] = 17;
  p[H - 1] = 29;
  small(p);
  resize(H);
  big(p + H);
  paint(p + H, H);
  int pid = fork();
  check(pid >= 0, "mixed fork");
  if (!pid) {
    check(p[0] == 17 && p[H - 1] == 29, "lazy values copied");
    check(pgpte(p + P) == 0, "child lazy hole");
    check(p[P] == 0, "child lazy zero fault");
    p[P] = 71;
    big(p + H);
    verify(p + H, H);
    exit(0);
  }
  joined(pid);
  check(pgpte(p + P) == 0, "parent hole unchanged");
}

// «Память помнит прошлое»: 75 раз создаём, разрезаем, полностью освобождаем
// и заново отображаем тот же VA, включая пустую таблицу уровня 0.
static void
reuse(void)
{
  char *p = aligned();
#ifdef HUGEPAGE_TEST
  int chunks = hpctl(HP_SUPERFREE, 0);
#endif
  for (step = 0; step < 75; step++) {
    resize(2 * H);
    big(p);
    big(p + H);
    zero(p, 2 * H);
    memset(p, 0xd3, 2 * H);
    resize(-P);
    small(p + H);
    resize(-(2 * H - P));
#ifdef HUGEPAGE_TEST
    check(hpctl(HP_SUPERFREE, 0) == chunks, "exact chunks after reuse");
#endif
  }
  resize(2 * H);
  big(p);
  big(p + H);
  zero(p, 2 * H);
}

// Реальное исчерпание пула при наличии обычной памяти. Родитель держит все
// чанки; fork обязан скопировать 32 МБ по 4 КБ и точно откатить частичный
// fallback при инъекции. Данные в каждой части не зависят от непрерывности PA.
static void
pool_exhaustion(void)
{
  char *p = aligned();
  resize(NSUPERPG * H);
  for (int k = 0; k < NSUPERPG; k++) {
    big(p + k * H);
    for (int j = 0; j < H / P; j++) {
      p[k * H + j * P] = (char)(k + j);
      p[k * H + (j + 1) * P - 1] = (char)(k ^ j);
    }
  }
#ifdef HUGEPAGE_TEST
  check(hpctl(HP_SUPERFREE, 0) == 0, "pool exhausted");
  int budgets[] = {0, 1, 4, 16, 256, 700, 1100};
  for (int k = 0; k < sizeof(budgets) / sizeof(budgets[0]); k++) {
    int pages = hpctl(HP_PAGEFREE, 0);
    hpctl(HP_FAIL_AFTER, budgets[k]);
    int pid = fork();
    hpctl(HP_DISARM, 0);
    if (!pid)
      exit(3);
    check(pid == -1, "fork must fail inside fallback");
    check(hpctl(HP_PAGEFREE, 0) == pages, "fork fallback exact page rollback");
    check(hpctl(HP_SUPERFREE, 0) == 0, "fork fallback exact chunk rollback");
  }
#endif
  int pid = fork();
  check(pid >= 0, "fork fallback success");
  if (!pid) {
    for (int k = 0; k < NSUPERPG; k++) {
      small(p + k * H);
      for (int j = 0; j < H / P; j++) {
        check((uchar)p[k * H + j * P] == (uchar)(k + j), "fallback data start");
        check((uchar)p[k * H + (j + 1) * P - 1] == (uchar)(k ^ j),
              "fallback data end");
        p[k * H + j * P] ^= 1;
      }
    }
    exit(0);
  }
  joined(pid);
  for (int k = 0; k < NSUPERPG; k++)
    for (int j = 0; j < H / P; j++)
      check((uchar)p[k * H + j * P] == (uchar)(k + j), "fallback independent");
  // Ещё один новый большой диапазон теперь тоже должен состоять из 4 КБ.
  resize(H);
  for (int j = 0; j < H / P; j++)
    small(p + NSUPERPG * H + j * P);
  zero(p + NSUPERPG * H, H);
}

// Фиксированная короткая последовательность без отдельного фреймворка:
// модель — размер и детерминированный паспорт. Печатаем seed и номер шага,
// а перед операцией короткую историю: её достаточно для воспроизведения.
static void
sequence(void)
{
  char *p = aligned();
  uint64 size = 0;
  uint state = seed;
  for (step = 0; step < 12; step++) {
    state = state * 1664525 + 1013904223;
    uint64 next = H + (state % 513) * P;
    printf("  seed=%x step=%d size=%ld -> %ld fork=%d\n", seed, step, size,
           next, step % 3 == 0);
    uint64 retained = size < next ? size : next;
    verify(p, retained);
    resize(next - size);
    if (next > size)
      zero(p + size, next - size);
    verify(p, retained);
    size = next;
    paint(p, size);
    if (step % 3 == 0) {
      int pid = fork();
      check(pid >= 0, "sequence fork");
      if (!pid) {
        verify(p, size);
        p[0] ^= 1;
        exit(0);
      }
      joined(pid);
      verify(p, size);
    }
  }
}

#ifdef HUGEPAGE_TEST
// Родитель содержит обычный префикс, большой лист и обычный хвост.
// Бюджет = число страниц префикса + 6 служебных страниц fork:
// trapframe, root, две таблицы trampoline, две таблицы обычного префикса.
// Отказ приходится на хвост ПОСЛЕ успешного копирования большого листа.
static void
fork_rollback(void)
{
  char *p = aligned();
  resize(H + P);
  paint(p, H + P);
  int pages = hpctl(HP_PAGEFREE, 0), chunks = hpctl(HP_SUPERFREE, 0);
  hpctl(HP_FAIL_AFTER, (uint64)p / P + 6);
  int pid = fork();
  hpctl(HP_DISARM, 0);
  if (!pid)
    exit(3);
  check(pid == -1, "fork failure after whole leaf copied");
  check(hpctl(HP_PAGEFREE, 0) == pages, "whole fork exact ordinary rollback");
  check(hpctl(HP_SUPERFREE, 0) == chunks, "whole fork exact chunk rollback");
  big(p);
  verify(p, H + P);
  pid = fork();
  check(pid >= 0, "fork succeeds after disarm");
  if (!pid) {
    verify(p, H + P);
    exit(0);
  }
  joined(pid);
}

// Точные отказы demotion, роста после двух больших листьев и mapsuper
// после получения чанка. Во время отказа старые размер/данные/PTE неизменны.
static void
injected(void)
{
  char *p = aligned();
  resize(H);
  paint(p, H);
  uint64 before = pgpte(p);
  int chunks = hpctl(HP_SUPERFREE, 0);
  hpctl(HP_FAIL_AFTER, 0);
  char *rc = sbrk(-P);
  hpctl(HP_DISARM, 0);
  check(rc == SBRK_ERROR && sbrk(0) == p + H, "demotion OOM size");
  check(pgpte(p) == before, "demotion OOM PTE");
  verify(p, H);
  hpctl(HP_FAIL_AFTER, 0);
  rc = sbrk(2 * H + P); // два чанка успешно, обычная хвостовая страница — отказ
  hpctl(HP_DISARM, 0);
  check(rc == SBRK_ERROR && sbrk(0) == p + H, "growth partial rollback size");
  check(pgpte(p + H) == 0 && pgpte(p + 2 * H) == 0,
        "rollback removes all leaves");
  check(hpctl(HP_SUPERFREE, 0) == chunks, "growth exact chunks rollback");
  verify(p, H);
  hpctl(HP_FAIL_AFTER, 3);
  rc = sbrk(10 * P); // несколько обычных страниц уже установлены до отказа
  hpctl(HP_DISARM, 0);
  check(rc == SBRK_ERROR && sbrk(0) == p + H, "ordinary growth rollback size");
  check(pgpte(p + H) == 0, "ordinary rollback removes prefix");
  verify(p, H);
  resize(-P); // после снятия отказа demotion снова успешен
  small(p);
  // Новая ветвь уровня 2 требует страницу таблицы, даже при наличии чанка.
  uint64 old = (uint64)sbrk(0);
  check(sbrklazy((1L << 30) - old) != SBRK_ERROR, "sparse 1G boundary");
  chunks = hpctl(HP_SUPERFREE, 0);
  hpctl(HP_FAIL_AFTER, 0);
  rc = sbrk(H);
  hpctl(HP_DISARM, 0);
  check(rc == SBRK_ERROR && (uint64)sbrk(0) == (1L << 30), "mapsuper OOM size");
  check(pgpte((void *)(1L << 30)) == 0, "mapsuper OOM absent");
  check(hpctl(HP_SUPERFREE, 0) == chunks, "unpublished chunk returned");
  resize(H);
  big((char *)(1L << 30));
}

// Реальная нехватка обычной памяти: поштучный sbrk не создаёт суперстраницы.
// Сохраняем большой лист внизу и пытаемся уменьшить до его середины, когда
// kalloc уже исчерпан: даже освобождающий память shrink может отказать.
static void
ordinary_oom(void)
{
  char *p = aligned();
  resize(H);
  p[0] = 91;
  uint64 before = pgpte(p);
  int n = 0;
  while (sbrk(P) != SBRK_ERROR) {
    n++;
    check(n < 32768, "ordinary allocator bounded");
  }
  char *end = sbrk(0);
  printf("  ordinary OOM after %d pages\n", n);
  check(hpctl(HP_PAGEFREE, 0) == 0, "real ordinary exhaustion");
  check(sbrk((p + H - P) - end) == SBRK_ERROR, "real demotion OOM");
  check(sbrk(0) == end && pgpte(p) == before && p[0] == 91,
        "real OOM preserves state");
  check(fork() == -1, "real fork OOM");
  resize((p + H) - end); // целые обычные страницы удаляются без выделений
  resize(-P);
  small(p);
  check(p[0] == 91, "real OOM recovery data");
  resize(P);
  zero(p + H - P, P);
}
#endif

// Отдельный процесс заменяет себя этим же маленьким ELF, сохранив write-end
// pipe. Новый образ сообщает о завершённом exec и ждёт разрешения выйти.
// Родитель может проверить возврат чанков до wait, а обычные страницы — после.
static void
exec_release(void)
{
  int ready[2], ack[2];
  check(pipe(ready) == 0 && pipe(ack) == 0, "exec pipes");
#ifdef HUGEPAGE_TEST
  int chunks = hpctl(HP_SUPERFREE, 0);
#endif
  int pid = fork();
  check(pid >= 0, "exec fork");
  if (!pid) {
    close(ready[0]);
    close(ack[1]);
    char *p = aligned();
    resize(2 * H);
    resize(-P); // exec должен вернуть и WHOLE, и SPLIT
    p[0] = 4;
    char a[4], b[4];
    a[0] = '0' + ready[1];
    a[1] = 0;
    b[0] = '0' + ack[0];
    b[1] = 0;
    char *argv[] = {"hugepagetest", "exec-child", a, b, 0};
    exec(argv[0], argv);
    check(0, "exec failed");
  }
  close(ready[1]);
  close(ack[0]);
  char c;
  check(read(ready[0], &c, 1) == 1 && c == 'R', "exec handshake");
#ifdef HUGEPAGE_TEST
  check(hpctl(HP_SUPERFREE, 0) == chunks,
        "exact chunks after exec before wait");
#endif
  check(write(ack[1], "A", 1) == 1, "exec ack");
  close(ready[0]);
  close(ack[1]);
  joined(pid);
}

// Каждый сценарий выполняется в отдельном ребёнке. Снимки обычных страниц
// сравниваем только после wait: тогда freewalk уже убрал и пустые таблицы.
static void
run(char *name, void (*fn)(void))
{
  testname = name;
  step = 0;
#ifdef HUGEPAGE_TEST
  int chunks = hpctl(HP_SUPERFREE, 0), pages = hpctl(HP_PAGEFREE, 0);
#endif
  int pid = fork();
  check(pid >= 0, "test fork");
  if (!pid) {
    fn();
    exit(0);
  }
  joined(pid);
#ifdef HUGEPAGE_TEST
  check(hpctl(HP_SUPERFREE, 0) == chunks, "exact chunks after exit+wait");
  check(hpctl(HP_PAGEFREE, 0) == pages, "exact ordinary pages after exit+wait");
#endif
#ifdef HUGEPAGE_TEST
  printf("  resources restored: chunks=%d pages=%d\n", chunks, pages);
#endif
  printf("hugepagetest: %s OK\n", name);
}

int
main(int argc, char **argv)
{
  testname = "startup";
  initial = sbrk(0);
  if (argc == 4 && strcmp(argv[1], "exec-child") == 0) {
    char c;
    check(write(atoi(argv[2]), "R", 1) == 1, "exec ready");
    check(read(atoi(argv[3]), &c, 1) == 1 && c == 'A', "exec child ack");
    exit(0);
  }
  printf("hugepagetest: seed=%x NSUPERPG=%d\n", seed, NSUPERPG);
  run("selection", selection);
  run("passport-fork-demotion", copy_and_demote);
  run("kernel-io-permissions", kernel_io);
  run("shrink", shrinking);
  run("mixed-lazy", mixed_lazy);
  run("reuse-75", reuse);
  run("pool-exhaustion-fallback", pool_exhaustion);
  run("seeded-sequence", sequence);
  run("exec-release", exec_release);
#ifdef HUGEPAGE_TEST
  run("whole-fork-rollback", fork_rollback);
  run("injected-rollback", injected);
  run("ordinary-OOM", ordinary_oom);
#endif
  printf("hugepagetest: ALL TESTS PASSED\n");
  exit(0);
}
