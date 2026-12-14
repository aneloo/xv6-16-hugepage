// команды для тестовой сборки HUGEPAGE_TEST=1
#define HP_SUPERFREE  0 // получить число свободных чанков по 2 мб
#define HP_PAGEFREE   1 // получить число свободных страниц по 4 кб
#define HP_FAIL_AFTER 2 // включить отказ kalloc после заданного числа вызовов
#define HP_DISARM     3 // отключить искусственный отказ kalloc