#!/usr/bin/env python3
"""Диагностика неисправностей: каждый внедрённый отказ даёт свою тревогу, и нет ложных тревог.
Запуск: test_fdd.py <путь к bacs>"""
import subprocess, sys, tempfile

BACS = sys.argv[1]


def run(args, stdin=""):
    with tempfile.TemporaryDirectory() as d:   # bacs пишет журналы в текущую папку
        return subprocess.run([BACS, "--no-color", *args], input=stdin, capture_output=True,
                              text=True, cwd=d, timeout=120, check=True).stdout


# Демо-сценарий внедряет отказы по расписанию — каждый должен быть обнаружен.
demo = run(["--demo"])
for code in ["NO_FEEDBACK", "SENSOR_STUCK", "SENSOR_OFFLINE", "SENSOR_NOISY", "UNCOMMANDED_RUN",
             "HEAT_COOL_CONFLICT", "FALLBACK_MODE", "FILTER_CLOGGED", "TEMP_DEVIATION"]:
    assert f"[{code}]" in demo, f"демо: нет тревоги {code}"

# Серверная: вентилятор всегда на 20%. Чистый фильтр — без тревоги, забитый — с тревогой.
clean = run([], "run 600\nhistory\nquit\n")
assert "Серверная / Фильтр" not in clean, "ложная тревога фильтра в серверной"
clogged = run([], "fault 3 filter 95\nrun 60\nalarms\nquit\n")
assert "Серверная / Фильтр [FILTER_CLOGGED]" in clogged, "засор фильтра серверной не обнаружен"

# run ограничен сутками, иначе одна команда замораживает контроллер.
assert "не больше суток" in run([], "run 100000\nquit\n")
print("fdd: ok")
