Import("env")
import os
import re
import time

# Версия прошивки = номер из include/Project.h (PROJECT_VERSION) + дата сборки,
# например "v2.1.0-22.10.26". Номер меняют руками при выпуске, дата ставится сама.
#
# Раньше версия передавалась макросом в флаги компилятора (CPPDEFINES).
# Флаги меняются каждую минуту, а при смене флагов PlatformIO пересобирает
# ВСЕ файлы проекта и библиотек — сборка каждый раз шла с нуля.
#
# Теперь скрипт пишет версию в отдельный маленький файл src/version_auto.cpp.
# При сборке перекомпилируется только он (и выполняется компоновка),
# остальные файлы берутся готовыми из .pio/build.
# Файл перезаписывается, только если версия изменилась.
# В git его класть не нужно (он в .gitignore), руками не редактировать.

proj = os.path.join(env.subst("$PROJECT_INCLUDE_DIR"), "Project.h")
with open(proj, encoding="utf-8") as f:
    m = re.search(r'#define\s+PROJECT_VERSION\s+"([^"]+)"', f.read())
number = m.group(1) if m else "0.0.0"  # Нет номера в Project.h — сразу видно по версии
version = "v%s-%s" % (number, time.strftime("%d.%m.%y"))
path = os.path.join(env.subst("$PROJECT_SRC_DIR"), "version_auto.cpp")
content = (
    "// Создаётся автоматически скриптом version.py при каждой сборке. Не редактировать.\n"
    "const char *FIRMWARE_VERSION = \"%s\";\n" % version
)

old = None
if os.path.exists(path):
    with open(path, encoding="utf-8") as f:
        old = f.read()
if old != content:
    with open(path, "w", encoding="utf-8") as f:
        f.write(content)
