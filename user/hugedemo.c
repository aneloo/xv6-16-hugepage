#include "kernel/types.h"
#include "kernel/riscv.h"
#include "user/user.h"

// Любая ошибка прекращает демонстрацию ненулевым статусом. Внешний runner
// считает успехом только итоговый маркер и возврат приглашения оболочки.
static void
check(int ok, char *message)
{
  if (!ok) {
    printf("hugedemo: FAIL %s\n", message);
    exit(1);
  }
}

// Проверяем все 512 частей, а не только первую. Один и тот же лист для
// всех частей и выровненный PA подтверждают большое отображение уровня 1.
// Функция только читает PTE; владение памятью остается у процесса.
static void
show_super(char *base, int number)
{
  uint64 pte = pgpte(base);
  check(pte && PTE2PA(pte) % SUPERPGSIZE == 0, "выравнивание PA");
  check((pte & (PTE_V | PTE_R | PTE_W | PTE_U | PTE_X)) ==
          (PTE_V | PTE_R | PTE_W | PTE_U),
        "права суперстраницы");
  for (int i = 0; i < SUPERPGSIZE / PGSIZE; i++)
    check(pgpte(base + i * PGSIZE) == pte, "ожидался один большой лист");
  printf("  Суперстраница %d: VA=%p PA=%p PTE=%p\n", number, base,
         (void *)PTE2PA(pte), (void *)pte);
  printf(
    "  Размер 2 МБ; все 512 частей относятся к одному листу; права R/W/U.\n");
}

// Демонстрация для отдельного процесса в свежезагруженной xv6. Занимаем
// два чанка, выполняем частичное освобождение, полное освобождение и рост
// по тому же VA. При выходе даже после ошибки ресурсы уберет wait оболочки.
// В штатном ядре нет счетчика пула: здесь проверяем PTE и данные, а точный
// возврат ресурсов дополнительно проверяется режимом check.sh errors.
int
main(void)
{
  char *initial = sbrk(0);
  uint64 padding = SUPERPGROUNDUP((uint64)initial) - (uint64)initial;
  check(sbrk(padding) != SBRK_ERROR, "выравнивание кучи");
  char *base = sbrk(0);
  uint64 length = 2 * SUPERPGSIZE;
  printf("Демонстрация суперстраниц. Начало проверяемого диапазона VA=%p\n",
         base);
  check(sbrk(length) != SBRK_ERROR, "рост на 4 МБ");
  printf("Шаг 1. Выделено 4 МБ. Проверяем ровно две суперстраницы.\n");
  show_super(base, 1);
  show_super(base + SUPERPGSIZE, 2);
  for (uint64 i = 0; i < length; i++) {
    check(base[i] == 0, "первоначальное обнуление");
    base[i] = (char)((i / PGSIZE + i % PGSIZE) % 251 + 1);
  }
  printf("Шаг 2. Проверены нули и записан рисунок во все 4 МБ.\n");
  check(sbrk(-PGSIZE) != SBRK_ERROR, "частичное уменьшение");
  show_super(base, 1);
  char *second = base + SUPERPGSIZE;
  for (int i = 0; i < SUPERPGSIZE / PGSIZE - 1; i++) {
    uint64 pte = pgpte(second + i * PGSIZE);
    check(pte && PTE2PA(pte) == PTE2PA(pgpte(second)) + i * PGSIZE,
          "физические части после demotion");
    if (i)
      check(pte != pgpte(second), "после demotion ожидаются разные листья");
  }
  check(pgpte(base + length - PGSIZE) == 0, "последняя страница удалена");
  for (uint64 i = 0; i < length - PGSIZE; i++)
    check((uchar)base[i] == (i / PGSIZE + i % PGSIZE) % 251 + 1,
          "данные после demotion");
  printf("Шаг 3. Удалены последние 4 КБ. Первая суперстраница сохранена.\n");
  printf(
    "  Вторая разделена: 511 частей по 4 КБ сохранены, последняя не отображена.\n");
  printf("  Данные ниже новой границы полностью проверены.\n");
  check(sbrk(-(int)(length - PGSIZE)) != SBRK_ERROR, "полное освобождение");
  for (uint64 i = 0; i < length; i += PGSIZE)
    check(pgpte(base + i) == 0, "отображение осталось после освобождения");
  printf(
    "Шаг 4. Все 4 МБ освобождены. Все 1024 проверенных адреса не отображены.\n");
  check(sbrk(length) != SBRK_ERROR, "повторный рост");
  printf(
    "Шаг 5. Повторный рост по тому же VA. Снова получены две суперстраницы.\n");
  show_super(base, 1);
  show_super(second, 2);
  for (uint64 i = 0; i < length; i++)
    check(base[i] == 0, "обнуление повторно выданной памяти");
  check(sbrk(-(int)(length + padding)) != SBRK_ERROR, "итоговое освобождение");
  check(sbrk(0) == initial, "исходный размер кучи");
  printf(
    "Шаг 6. Повторно выданная память обнулена. Исходный размер кучи восстановлен.\n");
  printf("hugedemo: ALL TESTS PASSED\n");
  exit(0);
}
