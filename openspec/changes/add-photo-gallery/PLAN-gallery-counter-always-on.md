# План: убрать настройку «Правка счётчика по наведению» — счётчик активен всегда

## Постановка (словами пользователя)
«а правда, удали эту настройку, она бесполезна, пусть всегда работает так»

## Правильно понял
Чекбокс «Правка счётчика по наведению» в окне настроек галереи удаляется
целиком, вместе с ключом `galleryCounterEdit` в конфиге и его чтением/записью.
Наведение на счётчик всегда подсвечивает его, клик всегда открывает окно
«Перейти к фото». Никакого флага в коде не остаётся.

## Отношение к правилу «новые функции по умолчанию выключены»
Функция не новая: правка счётчика уже выпущена в составе галереи, а чекбокс был
единственным гейтом. Пользователь сам решил убрать переключатель («удали эту
настройку, она бесполезна»), поэтому правило о default false для новых функций
здесь не применяется - это удаление настройки существующей функции по явной
просьбе, а не добавление новой.

## Решение

1. **AppSettings** (`AppSettings.h`, `AppSettings.cpp`):
   - убрать поле `_galleryCounterEdit`, геттер `GalleryCounterEdit()` и сеттер;
   - убрать запись `galleryCounterEdit` в JSON и чтение `galleryCounterEdit`
     при загрузке. Старый ключ в существующем конфиге просто игнорируется.
2. **GalleryService** (`GalleryService.h`, `GalleryService.cpp`):
   - убрать `_counterEditEnabled` и `_SetCounterEdit`, а также Info-лог в
     `Start` (`GalleryService.cpp:984-986`), который печатает состояние флага;
   - обновить комментарии в `GalleryService.h:144, 276`, где упомянута
     настройка `GalleryCounterEdit`;
   - `_EnsureHoverTimer`, `_UpdateCounterHover`, тик таймера наведения и обе
     ветки LL-хука мыши (`WM_MOUSEMOVE`, `WM_LBUTTONDOWN/UP`) больше не проверяют
     флаг. `_EnsureHoverTimer` уже вызывается в `Start` (строка 1185), поэтому
     таймер создаётся в каждой сессии;
   - в `_Cleanup` убрать сброс флага (сбросы `_hoverActive`/`_hoverHighlighted`
     остаются).
3. **Окно настроек** (`GalleryService.cpp`):
   - убрать контрол `IDC_COUNTER_CHECK`, поля `State::counterCheck` (HWND) и
     `State::counterEdit`, ветки `WM_COMMAND`, `WM_DRAWITEM`, строку в
     `LayoutChildren` и в `ApplyFont`;
   - убрать вызов `_SetCounterEdit(state.counterEdit)` по OK;
   - высота окна настроек уменьшается на одну строку (240 → 210 DIP);
   - окно «Перейти к фото» (pageMode) не меняется.
4. **Ресурсы**: удалить строку `Gallery_Settings_CounterEdit` из
   `Resources.language-{en-US,ru,zh-Hans,zh-Hant}.resw` (в остальных языках её
   нет). `Gallery_CounterEdit_Title` и `Gallery_CounterEdit_Label` остаются:
   они принадлежат окну ввода страницы.
5. **Валидатор** (`tests/validate_photo_gallery_source.py`): добавить инвариант
   «счётчик доступен всегда»: в `GalleryService.cpp` нет `_counterEditEnabled`
   / `IDC_COUNTER_CHECK`, а ветки хука мыши для счётчика не гейтятся флагом.

## Инварианты (что не меняется)
- Наведение работает только в сессии галереи и при видимом окне статуса;
  подсветка снимается при уходе курсора и при открытии окна настроек.
- Клик по счётчику не открывает второе окно: guard `_menuOpen`/`_settingsOpen`
  и `_settingsOpenRequested` остаются.
- Окно статуса остаётся click-through: клик перехватывает LL-хук.
- `Space` и тултип не затрагиваются.

## Что не входит
- Поведение окна «Перейти к фото» (переход по номеру, клавиатура).
- Другие настройки слайдшоу (интервал, пауза, диагностика кучи).
- Внешний вид и подсветка счётчика.

## Затронутые файлы
`src/GMagpie/AppSettings.h`, `src/GMagpie/AppSettings.cpp`,
`src/GMagpie/GalleryService.h`, `src/GMagpie/GalleryService.cpp`,
`src/GMagpie/Resources.language-en-US.resw`,
`src/GMagpie/Resources.language-ru.resw`,
`src/GMagpie/Resources.language-zh-Hans.resw`,
`src/GMagpie/Resources.language-zh-Hant.resw`,
`tests/validate_photo_gallery_source.py`, `HANDOVER.md`.

## Что должно остаться без изменений
Фото-цепь, автопереход, меню, окно интервала, апскейлеры, диагностика кучи,
подсветка счётчика под наведением.

## Критерии завершения
- Сборка Release x64.
- `grep -i` по `src` для удаляемых токенов: `galleryCounterEdit`,
  `_counterEditEnabled`, `IDC_COUNTER_CHECK`, `Gallery_Settings_CounterEdit` -
  не встречаются (включая комментарии). `Gallery_CounterEdit_Title/Label`
  намеренно остаются: они принадлежат окну «Перейти к фото».
- Валидатор и `--self-test`, `tests/Run-PhotoGalleryTests.ps1`, проверки
  ресурсов/состояния/консистентности — без FAIL, CJK 0.
- Живой прогон (если ввод доступен): наведение подсвечивает счётчик, клик
  открывает «Перейти к фото». Если ввод в этом окружении не инжектируется,
  ограничение отмечается в журнале и проверяется кодом.
