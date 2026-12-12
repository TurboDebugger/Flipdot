# Сжимает веб-интерфейс из папки web/ в data/*.gz перед каждой сборкой.
# В LittleFS попадают только сжатые файлы; веб-сервер отдаёт их
# с заголовком Content-Encoding: gzip, браузер распаковывает сам.
# Редактировать нужно файлы в web/, папка data/ создаётся автоматически.
Import("env")
import gzip, os, shutil

project = env.subst("$PROJECT_DIR")
src = os.path.join(project, "web")
dst = os.path.join(project, "data")

os.makedirs(dst, exist_ok=True)
# Убираем старые файлы, чтобы в образ не попало ничего лишнего
for name in os.listdir(dst):
    path = os.path.join(dst, name)
    if os.path.isfile(path):
        os.remove(path)

for name in sorted(os.listdir(src)):
    path = os.path.join(src, name)
    if not os.path.isfile(path):
        continue
    with open(path, "rb") as f:
        raw = f.read()
    # mtime=0 — одинаковый результат при одинаковых исходниках
    packed = gzip.compress(raw, compresslevel=9, mtime=0)
    with open(os.path.join(dst, name + ".gz"), "wb") as f:
        f.write(packed)
    print("gzip_web: %-12s %6d -> %6d bytes" % (name, len(raw), len(packed)))
