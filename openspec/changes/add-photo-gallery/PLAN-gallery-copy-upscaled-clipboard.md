# План: «Копировать апскейлнутую в буфер» в контекстном меню галереи

## Постановка (словами пользователя)
После Ctrl+V-открытия картинки из буфера: «А потом я смогу скопировать в
буфер уже апскейлнутую? или там только сохранение в файл? мб Сохранить как
сделать?» и «и там уже будут варианты» (варианты апскейлеров в меню галереи
уже есть — копирование должно брать выбранный вариант).

## Правильно понял
В контекстном меню галереи рядом с существующим «Сохранить как…» добавить
варианты для буфера обмена: «Копировать апскейлнутую в буфер» (текущий
выбранный вариант апскейлера применяется к текущей странице, обработанный
кадр кладётся в буфер) и «Копировать оригинал в буфер» (всегда исходное
фото, даже если апскейл применён). «Сохранить как» (файловый диалог) уже
есть и не меняется.

## Диагноз
- «Сохранить как» уже работает во всех сессиях галереи: пункт меню
  `ID_SAVE_AS` (`GalleryService.cpp:2543`) → `_SaveCurrentAs` →
  `ScalingService::SavePhotoUpscaled` → `Renderer::SavePhotoUpscaled`
  (`Renderer.cpp:5683`): при готовом апскейле пишет выход последней стадии
  в PNG через `TakeScreenshot(savePath)`, иначе копирует исходный файл.
- В буфер этот путь не пишет: `_TakeScreenshotImpl` (`Renderer.cpp:8877`)
  после Map только сохраняет текстуру в файл (строки 9147-9176).
  Копирование в буфер есть только в другом конвейере скриншотов
  (`RendererScreenshot.cpp:422`, `ClipboardHelper::CopyProcessedImageToClipboard`)
  — его переиспользуем для пикселей стадии.
- Готовые тосты-строки: `Message_PhotoUpscaleNotReady` уже используется
  тем же путём; для успеха копирования нужна своя строка.
- Форматы буфера (проверено по Microsoft Learn «Standard Clipboard Formats»
  и практике приложений): стандартного JPEG-формата в Windows нет — только
  CF_BITMAP/CF_DIB/CF_DIBV5; PNG — регистрируемый формат, который добавляет
  источник и который понимают вставки. Один буфер может держать несколько
  форматов одной картинки, вставка берёт первый понятный ей. Поэтому
  JPEG-only сломает вставку в большинство приложений, а JPEG рядом с
  DIB+PNG безвреден: кто ищет JPEG, возьмёт его, остальные — PNG/DIB.

## Решение
1. **ClipboardHelper**: в `CopyProcessedImageToClipboard` рядом с CF_DIB и PNG
   добавить регистрируемый формат `JPEG` (WIC-энкодер JPEG, качество 90,
   те же пиксели/подготовка, что у PNG): буфер содержит DIB+PNG+JPEG.
   Честная граница: стандартного JPEG-формата нет, поэтому большинство
   приложений при вставке возьмут DIB или PNG; JPEG достанется только
   тем вставкам, которые ищут именно `JPEG`. PNG мы не убираем — иначе
   вставка сломается в массе приложений. Отказ JPEG-энкода не валит
   копирование — DIB+PNG остаются.
2. **Renderer**: `TakeScreenshot(..., bool copyToClipboardOnly = false)` и
   `_TakeScreenshotImpl` с тем же параметром: при `copyToClipboardOnly`
   после Map пиксели стадии идут в `ClipboardHelper::CopyProcessedImageToClipboard`
   (формат/размер/HDR — как у экспорта в файл), файл не пишется, тост —
   новая строка `Message_PhotoCopiedToClipboard`; при отказе — существующий
   `fail(ScreenshotEncodeFailed, "Copy to clipboard")`.
3. **Renderer::CopyPhotoUpscaledToClipboard(sourcePath)** — НЕ точное зеркало
   `SavePhotoUpscaled` (тот при PENDING молча копирует оригинал — для пункта
   «копировать апскейлнутую» это неверно). Отображение состояний явно:
   - `photoPage != page` (страница ещё не на экране) или состояние `PENDING`
     (показ идёт, апскейл ещё не применён) → тост
     `Message_PhotoUpscaleNotReady`, буфер не трогаем;
   - `NOT_NEEDED` (фото не меньше экрана или в цепи нет стадий) → оригинал
     в буфер (декод в фоне, см. ниже);
   - `APPLIED` → `TakeScreenshot(lastUpscale, max, max, {}, true)`.
   **Renderer::CopyPhotoOriginalToClipboard(sourcePath)** — всегда оригинал,
   при любом состоянии апскейла. Обе операции — `fire_and_forget` с try/catch
   и репортом ошибки (как `TakeScreenshot`): все нужные значения (путь,
   тост-колбэк, целевое окно) снимаются до первой приостановки, после
   `resume_background` обращение идёт только к локальным снимкам, а не к
   `this` (Renderer может быть уничтожен остановкой показа во время декода).
   Декод оригинала (`PhotoFrameSource::DecodeCanvas`) — на фоновом потоке
   с `winrt::init_apartment(multi_threaded)` перед WIC (как в
   `_PhotoOriginalThreadProc`; уже инициализированный MTA — не ошибка);
   показ не блокируется. Запись в буфер по завершении декода —
   `CopyProcessedImageToClipboard` (retry `OpenClipboard` в нём уже есть;
   альфа компонуется декодером над чёрным, как в показе), тост — захваченным
   колбэком, как в `_SaveSceneScreenshot`.
4. **Проброс** по цепочке как у SavePhotoUpscaled — обе операции:
   `ScalingWindow::CopyPhotoUpscaledToClipboard`/`::CopyPhotoOriginalToClipboard` →
   `ScalingRuntime::CopyPhotoUpscaled`/`::CopyPhotoOriginal` →
   `ScalingService::CopyPhotoUpscaled`/`::CopyPhotoOriginal`.
5. **Меню галереи**: `ID_COPY_UPSCALED = 2006` и `ID_COPY_ORIGINAL = 2007`
   сразу после «Сохранить как», тексты `Gallery_Menu_CopyUpscaled` и
   `Gallery_Menu_CopyOriginal`; обработчики `_CopyCurrentUpscaled()` и
   `_CopyCurrentOriginal()`: `_CancelPendingAuto(true)` и вызов
   ScalingService с путём текущей страницы. Работает в любой сессии
   (включая clipboard-сессию: временный файл не перезаписывается,
   копируется обработанный кадр или декодированный оригинал).
6. **Ресурсы**: `Gallery_Menu_CopyUpscaled`, `Gallery_Menu_CopyOriginal` и
   `Message_PhotoCopiedToClipboard` в en-US, ru, zh-Hans, zh-Hant.
7. **Валидатор**: инвариант `copy-upscaled-to-clipboard` + регрессия.

## Инварианты (что не меняется)
- «Сохранить как» работает как раньше (файл, диалог, fallback на копию оригинала).
- Варианты апскейлеров в меню — те же; копируется ровно выбранный вариант.
- Страница без готового апскейла (не на экране или PENDING): тост «ещё не
  готов», буфер не меняется. Оригинал копируется только в NOT_NEEDED
  (пункт апскейльнутой) и всегда в пункте оригинала.
- Обычный скриншотный путь (Overlay) не затрагивается: новый параметр по
  умолчанию false.
- Clipboard-сессия после копирования не сохраняется (прежнее подавление
  `_PersistSession` не меняется).
- Фоновые копирования не трогают `this` после `resume_background` и не
  блокируют поток показа; COM/WIC на фоне инициализируется явно.

## Что не входит
- Ctrl+C как горячая клавиша копирования (только пункт меню).
- Копирование в lite-галерее отдельно (тот же GalleryService — пункт меню
  появится и там, это следствие, а не отдельная работа).

## Затронутые файлы
`src/GMagpie.Core/Renderer.h`, `src/GMagpie.Core/Renderer.cpp`,
`src/GMagpie.Core/ClipboardHelper.cpp`,
`src/GMagpie.Core/ScalingWindow.h`, `src/GMagpie.Core/ScalingWindow.cpp`,
`src/GMagpie.Core/include/ScalingRuntime.h`, `src/GMagpie.Core/ScalingRuntime.cpp`,
`src/GMagpie/ScalingService.h`, `src/GMagpie/ScalingService.cpp`,
`src/GMagpie/GalleryService.cpp`,
`src/GMagpie/Resources.language-{en-US,ru,zh-Hans,zh-Hant}.resw`,
`tests/validate_photo_gallery_source.py`, `HANDOVER.md`.

## Что должно остаться без изменений
SavePhotoUpscaled и TakeScreenshot для существующих вызовов, меню (кроме
нового пункта), clipboard-сессия Ctrl+V.

## Критерии завершения
- Сборка Release x64.
- `grep`: пункт меню и цепочка CopyPhotoUpscaled на месте;
  `copyToClipboardOnly` по умолчанию false.
- Валидатор + `--self-test`, CPU-тесты, ресурсы, state — без FAIL, CJK 0.
- Живой прогон: показ → ПКМ → «Копировать апскейлнутую в буфер» → в буфере
  картинка размером с выход апскейла и формат `JPEG` среди форматов буфера
  (проверка STA-скриптом); вставка в Paint работает (DIB/PNG на месте).
  Если клик по меню в окружении не инжектится, отмечается границей и
  проверяется кодом + пользователем.
