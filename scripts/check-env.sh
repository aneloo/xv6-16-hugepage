#!/usr/bin/env bash
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root"
echo '[Окружение] Проверяем необходимые инструменты.'
for tool in make gcc perl python3 bc git qemu-system-riscv64; do
  command -v "$tool" >/dev/null || { echo "Не найден: $tool" >&2; exit 1; }
done
if [[ -n ${TOOLPREFIX:-} ]]; then
  prefix=$TOOLPREFIX
else
  prefix=
  for candidate in riscv64-unknown-elf- riscv64-elf- riscv64-none-elf- riscv64-linux-gnu- riscv64-unknown-linux-gnu-; do
    if command -v "${candidate}gcc" >/dev/null; then prefix=$candidate; break; fi
  done
fi
[[ -n $prefix ]] || { echo 'Не найден RISC-V GCC' >&2; exit 1; }
for tool in gcc ld objcopy objdump; do command -v "${prefix}${tool}" >/dev/null; done
qversion=$(qemu-system-riscv64 --version | head -n 1)
python3 - "$qversion" <<'PY'
import re, sys
m = re.search(r'version (\d+)\.(\d+)', sys.argv[1])
if not m or tuple(map(int, m.groups())) < (7, 2):
    sys.exit('Нужен QEMU >= 7.2 (Makefile)')
PY
command -v clang-format-22 >/dev/null || {
  echo 'Нужен именно clang-format-22 для make fmt-check;' >&2
  exit 1
}
clang-format-22 --version | grep -E 'version 22\.' >/dev/null || { echo 'Неверная версия clang-format-22' >&2; exit 1; }
commit=$(git rev-parse HEAD)
printf 'Коммит исходной основы: %s\nЧисло процессоров QEMU: %s\n' "$commit" "${CPUS:-3}"
awk '/^#define NSUPERPG / { printf "Количество чанков по 2 МБ: %s\n", $3 }' kernel/param.h
echo '[Версии инструментов]'
"${prefix}gcc" --version | head -n 1
"${prefix}ld" --version | head -n 1
printf '%s\n' "$qversion"
clang-format-22 --version
python3 --version
echo '[ГОТОВО] Необходимые инструменты найдены.'
