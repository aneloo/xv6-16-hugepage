#!/usr/bin/env python3
"""Запускает неизменённый test-xv6.py с уборкой всей группы и внешним timeout."""
import os
from pathlib import Path
import signal
import subprocess
import sys

root = Path(__file__).resolve().parent.parent
quick = sys.argv[1:] == ['-q']
log = root / 'logs' / ('upstream-quick.log' if quick else 'upstream-full.log')
print(f"\n[Штатные тесты] {'Быстрый' if quick else 'Полный'} набор usertests.", flush=True)
print(f"[Лог] {log}", flush=True)
print("[Ожидание] Вывод записывается в лог и появится здесь после завершения.", flush=True)
cmd = [sys.executable, './test-xv6.py'] + (['-q'] if quick else []) + ['usertests']
with log.open('wb') as out:
    proc = subprocess.Popen(cmd, cwd=root, stdout=out, stderr=subprocess.STDOUT,
                            start_new_session=True)
    try:
        rc = proc.wait(timeout=420 if quick else 900)
    except (subprocess.TimeoutExpired, KeyboardInterrupt):
        print("[ОШИБКА] Проверка прервана или превышено время ожидания.", file=sys.stderr)
        rc = 1
    finally:
        # Исходный q.stop() останавливает make, но может оставить его QEMU.
        try:
            os.killpg(proc.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        proc.wait()
text = log.read_text(errors='replace')
print(text)
if rc or 'ALL TESTS PASSED' not in text or 'panic:' in text or 'FAILED' in text:
    print(f"[ОШИБКА] Штатные тесты не пройдены. Лог: {log}", file=sys.stderr)
    sys.exit(1)
print("[УСПЕХ] Штатные тесты пройдены.")
