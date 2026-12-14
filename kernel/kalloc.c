// распределитель физической памяти для пользовательских процессов,
// стеков ядра, страниц таблиц страниц
// и буферов каналов
// выделяет целые страницы размером 4096 байт

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"
#ifdef HUGEPAGE_TEST
#include "proc.h"
#endif

void freerange(void *pa_start, void *pa_end);

extern char end[]; // первый адрес после ядра
                   // определяется в kernel.ld

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  if (SUPERPOOL_START % SUPERPGSIZE || PHYSTOP % SUPERPGSIZE ||
      PGROUNDUP((uint64)end) > SUPERPOOL_START) //добавили проверку
    panic("kinit: pool boundary");
  superinit();
  //передаем не до конца физ памяти а до начала чанков
  freerange(end, (void *)SUPERPOOL_START);
#ifdef HUGEPAGE_TEST
  supertest();
#endif
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char *)PGROUNDUP((uint64)pa_start);
  for (; p + PGSIZE <= (char *)pa_end; p += PGSIZE)
    kfree(p);
}

// освобождает страницу физической памяти, на которую указывает pa
// обычно эта страница должна быть получена вызовом kalloc()
// исключение составляет инициализация распределителя,
// смотри kinit выше
void
kfree(void *pa)
{
  struct run *r;

  if (((uint64)pa % PGSIZE) != 0 || (char *)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // части разрезанного чанка возвращаются только в пул
  // проверка его состояния и заливка выполняются
  // под одним локом до публикации чанка
  if ((uint64)pa >= SUPERPOOL_START) {
    superpool_page_freed((uint64)pa);
    return;
  }

  // заполняем мусором для обнаружения висячих ссылок
  memset(pa, 1, PGSIZE);

  r = (struct run *)pa;

  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}

// выделяет одну страницу физической памяти размером 4096 байт
// возвращает указатель, который может использовать ядро
// возвращает 0, если память выделить не удалось
void *
kalloc(void)
{
  struct run *r;

#ifdef HUGEPAGE_TEST
  // счетчик принадлежит вызывающему процессу, в том числе при kfork
  // до первого пользовательского процесса myproc() возвращает 0
  struct proc *p = myproc();     //указатель на текущий процесс
  if (p && p->hp_fail_enabled) { //проверка режима и включенный отказ
    if (p->hp_fail_after == 0)
      return 0;
    p->hp_fail_after--;
  }
#endif
  acquire(&kmem.lock);
  r = kmem.freelist;
  if (r)
    kmem.freelist = r->next;
  release(&kmem.lock);

  if (r)
    memset((char *)r, 5, PGSIZE); // заполняем мусором
  return (void *)r;
}

#ifdef HUGEPAGE_TEST
// снимок обычного списка свободных страниц
// вызывать в состоянии покоя, после wait, а не во время fork
// считает также страницы таблиц
// пустые таблицы живого процесса все еще заняты
int
kfreecount(void)
{
  int n = 0;
  acquire(&kmem.lock);
  for (struct run *r = kmem.freelist; r; r = r->next)
    n++;
  release(&kmem.lock);
  return n;
}
#endif