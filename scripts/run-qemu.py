#!/usr/bin/env python3
"""Минимальный runner: shell xv6 не передаёт exit code, ждём маркер и prompt.
Ошибки ребёнка обязан собрать hugepagetest; panic/FAIL/EOF/timeout — ошибка.
Процессная группа гарантирует уборку make и QEMU даже при Ctrl-C.
"""
import argparse
import os
from pathlib import Path
import re
import selectors
import signal
import subprocess
import sys
import time


def main():
    parser = argparse.ArgumentParser(description="Запуск проверки xv6 в QEMU с сохранением лога.")
    parser.add_argument("command", help="команда для оболочки xv6")
    parser.add_argument("success", help="ожидаемая строка результата")
    parser.add_argument("log", type=Path, help="файл исходного вывода QEMU")
    parser.add_argument("--timeout", type=int, default=240)
    parser.add_argument("--panic", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    args.log.parent.mkdir(parents=True, exist_ok=True)
    label = args.command or "проверка ожидаемой остановки ядра"
    print(f"\n[Запуск QEMU] {label}", flush=True)
    print(f"[Лог] {args.log.resolve()}", flush=True)
    print(f"[Ограничение времени] {args.timeout} с", flush=True)
    print("[Вывод xv6] Исходные сообщения ядра и тестов приведены ниже.", flush=True)
    proc = subprocess.Popen(["make", "qemu", f"CPUS={os.getenv('CPUS', '3')}"],
                            cwd=root, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            start_new_session=True)
    output = ""
    sent = False
    deadline = time.monotonic() + args.timeout
    selector = selectors.DefaultSelector()
    selector.register(proc.stdout, selectors.EVENT_READ)
    try:
        with args.log.open("wb") as log:
            while time.monotonic() < deadline:
                for key, _ in selector.select(0.2):
                    data = os.read(key.fd, 65536)
                    if not data:
                        raise RuntimeError("QEMU завершился до полного результата")
                    log.write(data)
                    log.flush()
                    sys.stdout.buffer.write(data)
                    sys.stdout.buffer.flush()
                    output += data.decode("utf-8", "replace")
                    if args.panic:
                        # UART может отдать "panic: " и сообщение разными
                        # чтениями. Сравниваем только законченную строку.
                        panic = re.search(r"panic:[^\r\n]*[\r\n]", output)
                        if panic:
                            if panic.group().strip() == args.success:
                                print("\n[УСПЕХ] Получена именно ожидаемая остановка ядра. Защитная проверка пройдена.", flush=True)
                                return 0
                            raise RuntimeError("неожиданная остановка ядра (panic)")
                    else:
                        if re.search(r"panic:|FAIL(?:ED)?|BROKEN", output):
                            raise RuntimeError("ядро или тест сообщил об ошибке")
                        if not sent and "$ " in output:
                            proc.stdin.write((args.command + "\n").encode())
                            proc.stdin.flush()
                            sent = True
                        if sent and args.success in output:
                            # Ждём также завершения процесса и возврата shell.
                            tail = output.split(args.success, 1)[1]
                            if "$ " in tail:
                                print(f"\n[УСПЕХ] Проверка «{label}» завершена, оболочка xv6 снова готова.", flush=True)
                                return 0
            raise RuntimeError("тайм-аут / неполный вывод")
    except (RuntimeError, KeyboardInterrupt) as exc:
        print(f"\n[ОШИБКА] {exc or 'проверка прервана пользователем'}. Лог: {args.log.resolve()}", file=sys.stderr)
        return 1
    finally:
        selector.close()
        try:
            os.killpg(proc.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()
        proc.stdin.close()
        proc.stdout.close()


if __name__ == "__main__":
    sys.exit(main())
