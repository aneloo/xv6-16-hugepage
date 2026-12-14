#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;

extern char etext[]; // kernel.ld sets this to end of kernel code.

extern char trampoline[]; // trampoline.S

// Make a direct-map page table for the kernel.
pagetable_t
kvmmake(void)
{
  pagetable_t kpgtbl;

  kpgtbl = (pagetable_t)kalloc();
  memset(kpgtbl, 0, PGSIZE);

  // uart registers
  kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

  // virtio mmio disk interface
  kvmmap(kpgtbl, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W);

  // PLIC
  kvmmap(kpgtbl, PLIC, PLIC, 0x4000000, PTE_R | PTE_W);

  // map kernel text executable and read-only.
  kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext - KERNBASE, PTE_R | PTE_X);

  // map kernel data and the physical RAM we'll make use of.
  kvmmap(kpgtbl, (uint64)etext, (uint64)etext, PHYSTOP - (uint64)etext,
         PTE_R | PTE_W);

  // map the trampoline for trap entry/exit to
  // the highest virtual address in the kernel.
  kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

  // allocate and map a kernel stack for each process.
  proc_mapstacks(kpgtbl);

  return kpgtbl;
}

// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, int perm)
{
  if (mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

// Initialize the kernel_pagetable, shared by all CPUs.
void
kvminit(void)
{
  kernel_pagetable = kvmmake();
}

// Switch the current CPU's h/w page table register to
// the kernel's page table, and enable paging.
void
kvminithart()
{
  // wait for any previous writes to the page table memory to finish.
  sfence_vma();

  w_satp(MAKE_SATP(kernel_pagetable));

  // flush stale entries from the TLB.
  sfence_vma();
}

// нужна, чтобы найти конкретную ячейку PTE на заданном уровне таблицы страниц
// это может быть уже используемая запись или пустое место, куда затем установят отображение
pte_t *
walk_to(pagetable_t pagetable, uint64 va, int target, int alloc)
{
  if (va >= MAXVA || target < 0 || target > 1)
    return 0;
  for (int level = 2; level > target; level--) {
    pte_t *pte = &pagetable[PX(level, va)]; //извлекаем индекс
    if (*pte & PTE_V) {
      if (PTE_IS_LEAF(*pte))
        return 0; // проверка для случая если надо ниже
      pagetable = (pagetable_t)PTE2PA(*pte); //след таблица
    } else {
      pagetable_t child; // указатель на новую таблицу
      if (!alloc || (child = (pagetable_t)kalloc()) == 0)
        return 0;
      memset(child, 0, PGSIZE);
      *pte = PA2PTE(child) | PTE_V; //делаем запись
      pagetable = child;
    }
  }
  return &pagetable[PX(target, va)]; // возврат указателя
}

// Совместимый обход только до уровня 0: внутри суперстраницы возвращает 0.
// В частности, mappages/uvmclear не могут изменить один кусок большого листа.
pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  return walk_to(pagetable, va, 0, alloc);
}

// нужна, чтобы найти существующее отображение виртуального адреса
// возвращаем размер если есть и указатель на запись PTE
pte_t *
walk_leaf(pagetable_t pagetable, uint64 va, uint64 *pgsize)
{
  if (va >= MAXVA)
    return 0;
  for (int level = 2; level >= 0; level--) {
    pte_t *pte = &pagetable[PX(level, va)]; //вычисляем индекс
    if (!(*pte & PTE_V))
      return 0;
    if (PTE_IS_LEAF(*pte)) {
      if (level == 2)
        panic("walk_leaf: 1G unsupported");
      uint64 size = level == 1 ? SUPERPGSIZE : PGSIZE;
      if (PTE2PA(*pte) % size) //физ адрес начала страницы
        panic("walk_leaf: alignment");
      if (pgsize)
        *pgsize = size;
      return pte;
    }
    if (level == 0)
      panic("walk_leaf: level zero table");
    pagetable = (pagetable_t)PTE2PA(*pte);
  }
  return 0;
}

//возврат физ адрес
uint64
walkaddr(pagetable_t pagetable, uint64 va)
{
  uint64 size;
  pte_t *pte = walk_leaf(pagetable, va, &size);
  if (!pte || !(*pte & PTE_U))
    return 0;
  return PTE2PA(*pte) + (PGROUNDDOWN(va) & (size - 1));
}

// подключает уже выделенный физический чанк размером 2 МБ к виртуальному адресу процесса
int
mapsuper(pagetable_t pagetable, uint64 va, uint64 pa, int perm)
{
  if (va % SUPERPGSIZE || pa % SUPERPGSIZE)
    panic("mapsuper: alignment");
  pte_t *pte = walk_to(pagetable, va, 1, 1);
  if (!pte)
    return -1;
  if (*pte & PTE_V) {
    if (PTE_IS_LEAF(*pte))
      return -1;
    pagetable_t child = (pagetable_t)PTE2PA(*pte); // таблица ребенок укзатель
    for (int i = 0; i < 512; i++)
      if (child[i] != 0)
        return -1;
    *pte = 0;
    kfree(child);
  }
  *pte = PA2PTE(pa) | perm | PTE_V;
  return 0;
}

// Create PTEs for virtual addresses starting at va that refer to
// physical addresses starting at pa.
// va and size MUST be page-aligned.
// Returns 0 on success, -1 if walk() couldn't
// allocate a needed page-table page.
int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, int perm)
{
  uint64 a, last;
  pte_t *pte;

  if ((va % PGSIZE) != 0)
    panic("mappages: va not aligned");

  if ((size % PGSIZE) != 0)
    panic("mappages: size not aligned");

  if (size == 0)
    panic("mappages: size");

  a = va;
  last = va + size - PGSIZE;
  for (;;) {
    if ((pte = walk(pagetable, a, 1)) == 0)
      return -1;
    if (*pte & PTE_V)
      panic("mappages: remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
    if (a == last)
      break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t
uvmcreate()
{
  pagetable_t pagetable;
  pagetable = (pagetable_t)kalloc();
  if (pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

//удаляет отображения указанного виртуального диапазона
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  if (va % PGSIZE || va > MAXVA || npages > (MAXVA - va) / PGSIZE)
    panic("uvmunmap: range");
  uint64 end = va + npages * PGSIZE; //конец диапазона
  for (uint64 a = va; a < end;) {
    uint64 size;
    pte_t *pte = walk_leaf(pagetable, a, &size);
    if (!pte) {
      a += PGSIZE;
      continue;
    }
    if (a % size || size > end - a)
      panic("uvmunmap: partial superpage");
    uint64 pa = PTE2PA(*pte);
    *pte = 0;
    if (do_free) {
      if (size == SUPERPGSIZE)
        superfree((void *)pa);
      else
        kfree((void *)pa);
    }
    a += size;
  }
}

// увеличивает выделенную память на соответствующий размер до newsz

uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, int xperm,
         int allow_super)
{
  if (newsz < oldsz)
    return oldsz;
  if (newsz > TRAPFRAME) //не служебная часть
    return 0;
  uint64 start = PGROUNDUP(oldsz), a = start;
  int perm = PTE_R | PTE_U | xperm;
  while (a < newsz) {
    uint64 size = PGSIZE;
    char *mem = 0; // указатель на текущую память
    if (allow_super && a % SUPERPGSIZE == 0 && newsz - a >= SUPERPGSIZE) {
      mem = superalloc();
      if (mem)
        size = SUPERPGSIZE;
    }
    if (!mem)
      mem = kalloc();
    if (!mem)
      goto err;
    memset(mem, 0, size);
    int rc = size == SUPERPGSIZE
               ? mapsuper(pagetable, a, (uint64)mem, perm)
               : mappages(pagetable, a, size, (uint64)mem, perm);
    if (rc != 0) {
      if (size == SUPERPGSIZE)
        superfree(mem);
      else
        kfree(mem);
      goto err;
    }
    a += size;
  }
  return newsz;
err:
  uvmunmap(pagetable, start, (a - start) / PGSIZE, 1);
  return 0;
}

// заменяет большой лист таблицей из 512 обычных листьев без перемещения данных
// сама память здесь не освобождается; новую таблицу выделяем до изменения PTE
int
uvmdemote(pagetable_t pagetable, uint64 va)
{
  uint64 size;
  pte_t *pte = walk_leaf(pagetable, va, &size);
  if (!pte || size != SUPERPGSIZE)
    panic("uvmdemote: not superpage");
  pagetable_t child = (pagetable_t)kalloc();
  if (!child)
    return -1;
  uint64 pa = PTE2PA(*pte), flags = PTE_FLAGS(*pte);
  for (int i = 0; i < 512; i++)
    child[i] = PA2PTE(pa + i * PGSIZE) | flags;
  superpool_split(pa);
  *pte = PA2PTE(child) | PTE_V;
  sfence_vma(); // сбрасываем сохраненные переводы адресов на текущем процессоре
  return 0;
}

// уменьшает выделенную память
uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if (newsz >= oldsz)
    return oldsz;
  uint64 keep = PGROUNDUP(newsz), end = PGROUNDUP(oldsz);
  if (keep == end) // если границы совпали то освобождение не требуется
    return newsz;
  uint64 size;
  pte_t *pte = walk_leaf(pagetable, keep, &size);
  if (pte && size == SUPERPGSIZE && keep % SUPERPGSIZE &&
      uvmdemote(pagetable, keep) < 0)
    return oldsz;
  uvmunmap(pagetable, keep, (end - keep) / PGSIZE, 1);
  return newsz;
}

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void
freewalk(pagetable_t pagetable)
{
  // there are 2^9 = 512 PTEs in a page table.
  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) && (pte & (PTE_R | PTE_W | PTE_X)) == 0) {
      // this PTE points to a lower-level page table.
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if (pte & PTE_V) {
      panic("freewalk: leaf");
    }
  }
  kfree((void *)pagetable);
}

// Free user memory pages,
// then free page-table pages.
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if (sz > 0)
    uvmunmap(pagetable, 0, PGROUNDUP(sz) / PGSIZE, 1);
  freewalk(pagetable);
}

// Копирует смешанную пользовательскую память, включая guard без PTE_U,
// в независимые блоки ребёнка; lazy-дырки сохраняются. Параметр sz относится
// к родителю: np->sz ещё 0. Для суперстраницы пробуем целый чанк; когда пул
// пуст, один и тот же цикл копирует её по 4 КБ с правильным смещением PA.
// i — точная граница обработанного диапазона, продвигается ПОСЛЕ каждого
// успешного отображения (в том числе посреди fallback). При отказе текущий
// неопубликованный блок возвращается отдельно, [0,i) снимается без аллокаций.
// Пустые таблицы впоследствии освободит freeproc/freewalk даже при np->sz=0.
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  uint64 i = 0;
  while (i < sz) {
    uint64 size;
    pte_t *pte = walk_leaf(old, i, &size);
    if (!pte) {
      i += PGSIZE;
      continue;
    }
    // Shrink на несколько байтов сохраняет последнюю физическую страницу;
    // поэтому здесь граница округлена до 4 КБ, но никогда не до 2 МБ.
    if (size == SUPERPGSIZE &&
        SUPERPGROUNDDOWN(i) + SUPERPGSIZE > PGROUNDUP(sz))
      panic("uvmcopy: super beyond rounded sz");
    uint64 pa = PTE2PA(*pte) + (i & (size - 1));
    uint flags = PTE_FLAGS(*pte);
    char *mem = 0;
    uint64 step = PGSIZE;
    if (size == SUPERPGSIZE && i % SUPERPGSIZE == 0) {
      mem = superalloc();
      if (mem)
        step = SUPERPGSIZE;
    }
    if (!mem)
      mem = kalloc();
    if (!mem)
      goto err;
    memmove(mem, (void *)pa, step);
    int rc = step == SUPERPGSIZE ? mapsuper(new, i, (uint64)mem, flags)
                                 : mappages(new, i, step, (uint64)mem, flags);
    if (rc != 0) {
      if (step == SUPERPGSIZE)
        superfree(mem);
      else
        kfree(mem);
      goto err;
    }
    i += step;
  }
  return 0;
err:
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}

// mark a PTE invalid for user access.
// used by exec for the user stack guard page.
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;

  pte = walk(pagetable, va, 0);
  if (pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
}

// Copy from kernel to user.
// Copy len bytes from src to virtual address dstva in a given page table.
// Return 0 on success, -1 on error.
int
copyout(pagetable_t pagetable, uint64 psz, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;
  pte_t *pte;

  while (len > 0) {
    va0 = PGROUNDDOWN(dstva);
    if (va0 >= MAXVA)
      return -1;

    pa0 = walkaddr(pagetable, va0);
    if (pa0 == 0) {
      if ((pa0 = vmfault(pagetable, psz, va0, 0)) == 0) {
        return -1;
      }
    }

    // Проверяем права фактического листа уровня 0 ИЛИ 1; walk до уровня 0
    // для суперстраницы закономерно вернул бы 0. Смещение уже учтено walkaddr.
    pte = walk_leaf(pagetable, va0, 0);
    // forbid copyout over read-only user text pages.
    if (!pte || (*pte & PTE_W) == 0)
      return -1;

    n = PGSIZE - (dstva - va0);
    if (n > len)
      n = len;
    memmove((void *)(pa0 + (dstva - va0)), src, n);

    len -= n;
    src += n;
    dstva = va0 + PGSIZE;
  }
  return 0;
}

// Copy from user to kernel.
// Copy len bytes to dst from virtual address srcva in a given page table.
// Return 0 on success, -1 on error.
int
copyin(pagetable_t pagetable, uint64 psz, char *dst, uint64 srcva, uint64 len)
{
  uint64 n, va0, pa0;

  while (len > 0) {
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, va0);
    if (pa0 == 0) {
      if ((pa0 = vmfault(pagetable, psz, va0, 1)) == 0) {
        return -1;
      }
    }
    n = PGSIZE - (srcva - va0);
    if (n > len)
      n = len;
    memmove(dst, (void *)(pa0 + (srcva - va0)), n);

    len -= n;
    dst += n;
    srcva = va0 + PGSIZE;
  }
  return 0;
}

// Copy a null-terminated string from user to kernel.
// Copy bytes to dst from virtual address srcva in a given page table,
// until a '\0', or max.
// Return 0 on success, -1 on error.
int
copyinstr(pagetable_t pagetable, uint64 psz, char *dst, uint64 srcva,
          uint64 max)
{
  uint64 n, va0, pa0;
  int got_null = 0;

  while (got_null == 0 && max > 0) {
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, va0);
    if (pa0 == 0) {
      if ((pa0 = vmfault(pagetable, psz, va0, 1)) == 0) {
        return -1;
      }
    }
    n = PGSIZE - (srcva - va0);
    if (n > max)
      n = max;

    char *p = (char *)(pa0 + (srcva - va0));
    while (n > 0) {
      if (*p == '\0') {
        *dst = '\0';
        got_null = 1;
        break;
      } else {
        *dst = *p;
      }
      --n;
      --max;
      p++;
      dst++;
    }

    srcva = va0 + PGSIZE;
  }
  if (got_null) {
    return 0;
  } else {
    return -1;
  }
}

// allocate and map user memory if process is referencing a page
// that was lazily allocated in sys_sbrk().
// returns 0 if va is invalid or already mapped, or if
// out of physical memory, and physical address if successful.
uint64
vmfault(pagetable_t pagetable, uint64 psz, uint64 va, int read)
{
  uint64 mem;

  if (va >= psz)
    return 0;
  va = PGROUNDDOWN(va);
  if (ismapped(pagetable, va)) {
    return 0;
  }
  mem = (uint64)kalloc();
  if (mem == 0)
    return 0;
  memset((void *)mem, 0, PGSIZE);
  if (mappages(pagetable, va, PGSIZE, mem, PTE_W | PTE_U | PTE_R) != 0) {
    kfree((void *)mem);
    return 0;
  }
  return mem;
}

// Проверка наличия листа, без проверки U: guard уже отображён и lazy
// fault не должен заменять его новой доступной пользователю страницей.
int
ismapped(pagetable_t pagetable, uint64 va)
{
  return walk_leaf(pagetable, va, 0) != 0;
}
