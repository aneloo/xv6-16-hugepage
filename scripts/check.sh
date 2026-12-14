#!/usr/bin/env bash
set -euo pipefail
# Конфигурацию выбирает режим скрипта; оставшиеся в окружении флаги
# предыдущего ручного запуска не должны превратить normal в тестовую сборку.
unset HUGEPAGE_TEST HUGEPAGE_PANIC
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root"
mode=${1:-huge}
case "$mode" in
  quick) description='быстрые штатные тесты xv6';;
  demo) description='наглядная демонстрация выделения и освобождения суперстраниц';;
  huge) description='основные тесты суперстраниц';;
  full) description='полный набор штатных и собственных тестов';;
  errors) description='проверки отказов и возврата памяти';;
  *) echo 'Неизвестный режим. Доступны: quick, huge, full, errors, demo.' >&2; exit 2;;
esac
printf '\n Проверка лабораторной %s\n' "$description"
printf 'Папка проекта: %s\nЛоги: %s/logs\n' "$root" "$root"
result=0
mkdir -p logs
bash scripts/check-env.sh | tee "logs/env-$mode.log"
printf 'Режим: %s; тестовые проверки отказов: %s; начальное значение генератора: 0x13579bdf\n' "$mode" "$([[ $mode == errors || $mode == full ]] && echo 1 || echo 0)" | tee -a "logs/env-$mode.log"
# Всегда clean при смене конфигурации: make не отслеживает изменение CFLAGS.
build() {
  printf '\n[Сборка] Конфигурация. %s. Очистка предыдущей сборки.\n' "$1"
  make clean > "logs/clean-$1.log" 2>&1
  local name=$1; shift
  make -j"${JOBS:-4}" "$@" kernel/kernel fs.img > "logs/build-$name.log" 2>&1 || { echo "[ОШИБКА] Сборка не выполнена. Лог: $root/logs/build-$name.log" >&2; tail -60 "logs/build-$name.log"; return 1; }
  printf '[ГОТОВО] Ядро и образ диска собраны. Лог: %s/logs/build-%s.log\n' "$root" "$name"
}
run() { python3 scripts/run-qemu.py "$1" "$2" "logs/$3.log" --timeout "${4:-300}"; }
# Даже при ошибке тестовой сборки оставляем заново собранное обычное ядро
# и проверяем его загрузку. trap EXIT сохраняет исходный ненулевой статус.
restore() {
  rc=$?
  trap - EXIT
  printf '\n Возврат к обычной сборке без искусственных отказов \n'
  if ! build normal-restored; then exit 1; fi
  if ! run 'echo NORMAL_BOOT_OK' NORMAL_BOOT_OK normal-restored 60; then exit 1; fi
  if (( rc == 0 )); then
    echo '[УСПЕХ] Все выбранные проверки пройдены. Обычное ядро собрано и загружено.'
  else
    echo '[ОШИБКА] Часть проверок не пройдена. Обычное ядро собрано и загружено.' >&2
  fi
  exit "$rc"
}
printf '\n Форматирование. Проверка через clang-format-22.\n'
make fmt-check > logs/fmt-check.log 2>&1 || { echo '[ОШИБКА] Проверка форматирования не пройдена. См. logs/fmt-check.log.' >&2; cat logs/fmt-check.log; exit 1; }
echo 'Готово. Форматирование проверено.'
build normal
case "$mode" in
  quick) run 'usertests -q' 'ALL TESTS PASSED' usertests-quick 360;;
  demo) run hugedemo 'hugedemo: ALL TESTS PASSED' huge-demo 300;;
  huge) run hugepagetest 'hugepagetest: ALL TESTS PASSED' huge-normal 300;;
  full)
    # Штатный runner запускается без изменения его тестов; внешняя оболочка
    # ограничивает время и убирает всю группу, включая оставшийся QEMU.
    python3 scripts/run-upstream.py -q || result=1
    python3 scripts/run-upstream.py || result=1
    if (( result != 0 )); then
      echo 'Штатные тесты завершились с ошибкой. Запускаем оставшиеся проверки отдельно; общий результат останется неуспешным.'
      # Известный lazy_copy останавливает штатный набор раньше этих тестов.
      # Проверяем их отдельно; исходная ошибка сохраняет ненулевой result.
      for name in lazy_copyinstr lazy_sbrk partial_write unlinkcwd bigdir manywrites badwrite execout diskfull outofinodes; do
        run "usertests $name" 'ALL TESTS PASSED' "regression-$name" 600 || result=1
      done
    fi
    run hugepagetest 'hugepagetest: ALL TESTS PASSED' huge-normal 300 || result=1
    ;;
esac
if [[ $mode == errors || $mode == full ]]; then
  trap restore EXIT
  build diagnostic HUGEPAGE_TEST=1
  run hugepagetest 'hugepagetest: ALL TESTS PASSED' huge-diagnostic 420 || result=1
  for n in 1 2 3; do
    build "panic-$n" HUGEPAGE_TEST=1 HUGEPAGE_PANIC="$n"
    case $n in 1) expected='panic: superfree: state';; 2) expected='panic: super part: state';; 3) expected='panic: super split: state';; esac
    printf '\n[Защитная проверка %s/3] Здесь намеренно ожидается остановка ядра: %s\n' "$n" "$expected"
    python3 scripts/run-qemu.py '' "$expected" "logs/panic-$n.log" --panic --timeout 60
  done
fi

if [[ $mode != errors && $mode != full ]]; then
  if (( result == 0 )); then
    echo 'Успех. Выбранные проверки пройдены.'
  else
    echo 'Ошибка. Выбранные проверки не пройдены.' >&2
  fi
fi
exit "$result"
