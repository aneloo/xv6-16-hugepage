#include "types.h"
#include "param.h"
#include "riscv.h"
#include "memlayout.h"
#include "spinlock.h" //блокировку типа struct spinlock
#include "defs.h"

enum state { FREE, WHOLE, SPLIT };

static struct {
  struct spinlock lock; //блокировка пула
  int head;             //номер первого свободного чанка
  struct {
    enum state state;
    int next; //номер следующего свободного чанка
    int live; //количество занятых частей для сплит состояния
  } chunk[NSUPERPG];
} pool;

// проверяет адрес целого чанка и возвращает индекс его метаданных
// неверный адрес = ошибку ядра, не нехватка памяти
static int
chunkindex(uint64 pa)
{
  if (pa < SUPERPOOL_START || pa >= PHYSTOP || pa % SUPERPGSIZE)
    panic("super: address");
  return (pa - SUPERPOOL_START) / SUPERPGSIZE; //номер чанка
}

// выгружаем в общий пул свободный чанк
static void
publish(int i)
{
  pool.chunk[i].live = 0;
  pool.chunk[i].state = FREE;
  pool.chunk[i].next = pool.head;
  pool.head = i;
}

// однократная загрузочная инициализация до запуска других CPU
void
superinit(void)
{
  initlock(&pool.lock, "superpool");
  pool.head = -1;
  for (int i = 0; i < NSUPERPG; i++) {
    memset((void *)(SUPERPOOL_START + i * SUPERPGSIZE), 1, SUPERPGSIZE);
    publish(i);
  }
}

// возвращает выровненный чанк в исключительное владение или 0
void *
superalloc(void)
{
  acquire(&pool.lock); // блокировка пула
  int i = pool.head;
  if (i != -1) {
    if (pool.chunk[i].state != FREE || pool.chunk[i].live != 0)
      panic("superalloc: state");   // повреждение учета
    pool.head = pool.chunk[i].next; // удаление чанка
    pool.chunk[i].next = -1;
    pool.chunk[i].state = WHOLE;
  }
  release(&pool.lock); //разблокировка пула
  if (i == -1)
    return 0;
  return (void *)(SUPERPOOL_START + i * SUPERPGSIZE);
}

// освобождаем целый чанк
void
superfree(void *pa)
{
  int i = chunkindex((uint64)pa);
  acquire(&pool.lock);
  if (pool.chunk[i].state != WHOLE)
    panic("superfree: state");
  memset(pa, 1, SUPERPGSIZE);
  publish(i);
  release(&pool.lock);
}

// переводит whole в split с 512 занятыми частями. вызывает только demotion
void
superpool_split(uint64 pa)
{
  int i = chunkindex(pa);
  acquire(&pool.lock);
  if (pool.chunk[i].state != WHOLE || pool.chunk[i].live != 0)
    panic("super split: state");
  pool.chunk[i].live = SUPERPGSIZE / PGSIZE;
  pool.chunk[i].state = SPLIT;
  release(&pool.lock);
}

// возвращает одну 4кб часть splt-чанка, перенаправленную из kfree
void
superpool_page_freed(uint64 pa)
{
  if (pa % PGSIZE)
    panic("super part: alignment");
  int i = chunkindex(SUPERPGROUNDDOWN(pa));
  acquire(&pool.lock);
  if (pool.chunk[i].state != SPLIT || pool.chunk[i].live < 1 ||
      pool.chunk[i].live > SUPERPGSIZE / PGSIZE)
    panic("super part: state");
  memset((void *)pa, 1, PGSIZE); //затирка одной страницы
  if (--pool.chunk[i].live == 0)
    publish(i);
  release(&pool.lock);
}

#ifdef HUGEPAGE_TEST

int
superfreecount(void)
{
  int n = 0;
  acquire(&pool.lock);
  for (int i = pool.head; i != -1; i = pool.chunk[i].next)
    n++;
  release(&pool.lock);
  return n;
}

// Загрузочный тест до пользовательских процессов: исчерпание, уникальность,
// выравнивание, WHOLE -> FREE и возврат только после всех 512 частей SPLIT.
// Массив содержит исключительно блоки, которыми владеет этот тест.
void
supertest(void)
{
  void *blocks[NSUPERPG];
  for (int i = 0; i < NSUPERPG; i++) {
    blocks[i] = superalloc();
    if (!blocks[i] || (uint64)blocks[i] % SUPERPGSIZE)
      panic("supertest: alignment");
    for (int j = 0; j < i; j++)
      if (blocks[i] == blocks[j])
        panic("supertest: duplicate");
  }
  if (superalloc() || superfreecount() != 0)
    panic("supertest: exhaustion");
  superpool_split((uint64)blocks[0]);
  for (int i = 0; i < SUPERPGSIZE / PGSIZE; i++) {
    if (superfreecount() != 0)
      panic("supertest: early reuse");
    kfree((char *)blocks[0] + i * PGSIZE);
  }
  if (superfreecount() != 1)
    panic("supertest: split leak");
  for (int i = 1; i < NSUPERPG; i++)
    superfree(blocks[i]);
  if (superfreecount() != NSUPERPG)
    panic("supertest: whole leak");
#ifdef HUGEPAGE_PANIC
  // Каждый случай запускается отдельно; runner ждёт именно эту panic.
  void *p = superalloc();
#if HUGEPAGE_PANIC == 1
  superfree(p);
  superfree(p);
#elif HUGEPAGE_PANIC == 2
  kfree(p); // WHOLE нельзя отдавать по частям.
#elif HUGEPAGE_PANIC == 3
  superpool_split((uint64)p);
  superpool_split((uint64)p);
#else
#error Unknown HUGEPAGE_PANIC
#endif
  panic("supertest: expected panic");
#endif
  printk("superalloc: ALL TESTS PASSED (chunks=%d)\n", NSUPERPG);
}
#endif
