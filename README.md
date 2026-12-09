# pdf-compress

Кроссплатформенная (**Linux / macOS / Windows**) графическая утилита на **C11 + GTK 3** для сжатия PDF-файлов с помощью Ghostscript.

![Скриншот pdf-compress](data/screenshot.png)

## Возможности
- **Пакетная обработка и Drag & Drop:** перетаскивание одного или нескольких PDF-файлов (а также целых папок с PDF) в окно, плюс передача файлов через аргументы командной строки и меню «Открыть с помощью».
- **Реальный прогресс и отмена:** отображение прогресса по страницам, мгновенная отмена операции, статистика `до → после (экономия %)` по каждому файлу и по всей пачке.
- **Пресеты качества:**
  - *Экран* — 72 dpi (минимальный размер)
  - *Электронная книга* — 150 dpi (баланс качества и размера, по умолчанию)
  - *Печать* — 300 dpi
  - *Типография* — 300 dpi (сохранение цветопередачи)
  - *Свой DPI и качество JPEG* — разрешение 36–600 dpi, качество JPEG 10–100
- **Дополнительные параметры:**
  - выбор версии PDF (`1.5` по умолчанию со сжатием потоков объектов, `1.7`, `1.4`);
  - перевод в оттенки серого (Ч/Б);
  - дедупликация повторяющихся изображений (`-dDetectDuplicateImages=true`);
  - сохранение оригинала, если сжатый файл получился больше исходного.
- **Надёжность и безопасность:**
  - только `gtk+-3.0` на этапе сборки (GLib/GIO, `GSubprocess`) — без POSIX-потоков, `fork()` и платформенных заголовков;
  - запуск Ghostscript в песочнице `-dSAFER` с защитой от инъекции флагов через имена файлов;
  - атомарная запись через временный файл (безопасна даже при совпадении входного и выходного пути);
  - автопоиск `gs` / `gswin64c` и информационный баннер с подсказкой по установке, если Ghostscript не найден.

## Зависимости
- **Сборка:** компилятор C11 (`gcc` / `clang`), `pkg-config`, `gtk+-3.0`, `meson`, `ninja`.
- **Рантайм:** `ghostscript` (`gs` на Linux/macOS, `gswin64c.exe` на Windows).

### Установка зависимостей
* **Linux (Debian / Ubuntu):**
  ```sh
  sudo apt install build-essential meson ninja-build libgtk-3-dev ghostscript
  ```
* **macOS (Homebrew):**
  ```sh
  brew install gtk+3 pkg-config meson ninja ghostscript
  ```
* **Windows (MSYS2 UCRT64):**
  ```sh
  pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-gtk3 \
            mingw-w64-ucrt-x86_64-meson mingw-w64-ucrt-x86_64-ninja \
            mingw-w64-ucrt-x86_64-ghostscript
  ```

## Сборка и запуск

```sh
meson setup build --prefix=/usr
ninja -C build
./build/pdf-compress
```

Можно сразу передать файлы или папки в аргументах:
```sh
./build/pdf-compress document.pdf scans/
```

Установка в систему (на Linux также установит `.desktop` и иконки):
```sh
sudo ninja -C build install
```

## Структура проекта
```text
├── src/
│   ├── main.c          # Точка входа (GtkApplication, обработка аргументов)
│   ├── window.h / .c   # GTK 3 интерфейс, очередь файлов, Drag & Drop, настройки
│   ├── compressor.h/.c # Асинхронный движок на GSubprocess + Ghostscript
│   └── macos_icon.m    # Установка иконки в Dock на macOS
├── data/
│   ├── icons/          # Иконки приложения (16..256 px PNG)
│   ├── screenshot.png
│   └── pdf-compress.desktop
├── meson.build
└── LICENSE             # GNU GPL v3
```

## Лицензия
Проект распространяется под лицензией **GNU GPL v3** — подробнее в файле [LICENSE](LICENSE).
