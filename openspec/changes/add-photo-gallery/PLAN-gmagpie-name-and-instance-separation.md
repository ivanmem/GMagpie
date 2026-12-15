# План: имя «GMagpie» в панели + разделение экземпляров Magpie и GMagpie

## Постановка (словами пользователя)
1. «название слетело. Должно называться GMagpie» — на скриншоте в панели
   навигации главного окна написано «Magpie» вместо «GMagpie».
2. «И я до сих пор не могу одновременно запускать magpie и gmagpie,
   разделение сделай их, чтоб запускались вместе».

## Правильно понял
1. Заголовок в главном окне должен быть «GMagpie».
2. Обычный Magpie (локальная portable-сборка)
   и GMagpie должны запускаться и работать одновременно. Разделение делается
   со стороны GMagpie: его именованные объекты получают собственные имена,
   не совпадающие с именами Magpie. Сам Magpie не трогаем (это другой бинарь,
   его исходников в репозитории нет).

## Диагноз

### Симптом 1
Панель навигации главного окна показывает «Magpie».

### Механизм 1 (файл и сущность)
`src/GMagpie/TitleBarControl.xaml:29` — захардкожен `Text="Magpie"` у
`TitleTextBlock`. В UI есть ещё одна видимая подпись: кнопка открытия папки
логов `Content="Magpie"` в `SettingsPage.xaml:304` (рядом TouchHelper/Updater).
Заголовок окна (`MainWindow.cpp:418` — `L"GMagpie"`) и страница «О программе»
уже верные.

### Симптом 2
Второй запуск (Magpie при работающем GMagpie или наоборот) завершается:
процесс выходит, показав окно первого экземпляра.

### Механизм 2 (файл и сущность)
Обе программы — форк одной кодовой базы и используют одинаковые системные
имена, поэтому вторая видит «уже запущен»:
- мьютекс единственного экземпляра `SINGLE_INSTANCE_MUTEX_NAME =
  {4C416227-4A30-4A2F-8F23-8701544DD7D6}` (`CommonSharedConstants.h:4`,
  `App::_CheckSingleInstance`, `App.cpp:551-612`);
- мьютекс elevated-группы `ELEVATED_MUTEX_NAME` (`App.cpp:552`);
- зарегистрированные broadcast-сообщения `WM_MAGPIE_SHOWME`/`WM_MAGPIE_QUIT`
  (`CommonSharedConstants.h:46-47`): второй запуск шлёт `HWND_BROADCAST`, это
  сообщение видит и чужой экземпляры — повышенный экземпляр вообще разослал бы
  `QUIT` обеим программам;
- мьютекс TouchHelper `TOUCH_HELPER_SINGLE_INSTANCE_MUTEX_NAME`
  (`CommonSharedConstants.h:5`) и broadcast `MagpieScalingChanged`/
  `MagpieTouchHelper` (`:48-49`): хелперы обеих программ не различались бы;
- два поиска окна чужим процессом по имени класса:
  `FindWindow(SCALING_WINDOW_CLASS_NAME)` в TouchHelper (`TouchHelper/App.cpp:185`)
  и `FindWindow(TOUCH_HELPER_WINDOW_CLASS_NAME)` при остановке хелпера
  (`TouchHelper.cpp:207`) могли найти окно соседней программы.

Проверено по бинарю локальной portable-сборки Magpie: все
перечисленные GUID и строки присутствуют там дословно — это и есть причина
коллизии запуска.

### Первопричина
Форк не переименовал системные имена. Галерея в lite-режиме разделена суффиксом
`-Gallery` к тому же базовому GUID (`App.cpp:559`) — он не сталкивался с Magpie
только потому, что у Magpie такого суффикса нет.

### Исключённые кандидаты
- Конфиги: GMagpie пишет в `%LOCALAPPDATA%\Magpie\config\v4e`, portable-Magpie —
  в свой каталог/версию; запуска не блокируют.
- Имена классов окон (`Magpie_Main` и т.д.): классы окон per-process,
  запуска не блокируют. Менять будем только два класса, которые ищутся
  `FindWindow` через границу процессов (см. выше).
- Папка установки TouchHelper в System32 уже раздельная (`System32\GMagpie`).

## Решение
1. **Название**: `TitleBarControl.xaml:29` — `Text="Magpie"` → `Text="GMagpie"`;
   `SettingsPage.xaml:304` — `Content="Magpie"` → `Content="GMagpie"` (имя
   обработчика `LocateMagpieLogs` не трогаем — это внутренний метод).
2. **Новые GUID** (System32 мьютексов/GUID не требует; все три бинаря —
   GMagpie, TouchHelper, Updater — собираются из этого репозитория и
   разделяются консистентно):
   - `SINGLE_INSTANCE_MUTEX_NAME` → `{d25d7cdb-b813-432d-87a4-26acfc07c899}`
     (`CommonSharedConstants.h:4`);
   - `TOUCH_HELPER_SINGLE_INSTANCE_MUTEX_NAME` →
     `{042e39d1-9f11-4304-8634-112ae210862e}` (`:5`);
   - `ELEVATED_MUTEX_NAME` → `{ee3e3646-3834-4faa-929c-1e50406cf8b8}`
     (`App.cpp:552`).
   Lite-галерея сохраняет суффикс `-Gallery` поверх нового базового GUID.
3. **Зарегистрированные сообщения** — меняются только строковые значения,
   имена констант не трогаем (их переименование — лишний шум по всем файлам):
   - `WM_MAGPIE_SHOWME` → `L"WM_GMAGPIE_SHOWME"`;
   - `WM_MAGPIE_QUIT` → `L"WM_GMAGPIE_QUIT"`;
   - `WM_MAGPIE_SCALINGCHANGED` → `L"GMagpieScalingChanged"`;
   - `WM_MAGPIE_TOUCHHELPER` → `L"GMagpieTouchHelper"`.
4. **Классы окон для кросс-процессного FindWindow**:
   - `SCALING_WINDOW_CLASS_NAME` → `L"Window_GMagpie_967EB565-..."` (GUID та же);
   - `TOUCH_HELPER_WINDOW_CLASS_NAME` → `L"GMagpie_TouchHelper"`.
5. **Тесты и зонды**:
   - `tests/Run-XeSSFGCaptureSmoke.ps1:99` шлёт `WM_MAGPIE_QUIT` — обновить
     строку на `WM_GMAGPIE_QUIT`;
   - девять зондов ищут окно масштабирования по старому имени класса
     `Window_Magpie_967EB565-...` — заменить строку на новый класс:
     `tests/probe_magpie_gallery_coexistence.ps1`,
     `tests/probe_photo_gallery_{black,duplication,flash,flipblack,realbum,switchgap,toast,zorder}.ps1`.
6. **Документация**: `docs/Interact with Magpie programally.md` и
   `docs/以编程方式与 Magpie 交互.md` описывают внешний интерфейс
   (`MagpieScalingChanged`, `FindWindow(L"Window_Magpie_967EB565-...")`) —
   обновить на GMagpie-имена. Имена файлов не переименовываем (ссылки на них
   извне); upstream-Magpie упоминаем как использующий прежние Magpie-имена,
   но без точных старых литералов — иначе критерий grep ниже будет красным.
7. **Валидатор**: инвариант `gmagpie-instance-separated` — старые GUID/строки
   отсутствуют в `CommonSharedConstants.h` и `App.cpp`, новые присутствуют;
   регрессия для self-test.

## Инварианты (что не меняется)
- GMagpie по-прежнему один экземпляр: второй запуск GMagpie показывает окно
  первого и завершается; elevated-замена завершает только свой экземпляр.
- Magpie по-прежнему один экземпляр сам по себе; наши broadcast больше не
  доходят до него, его — до нас.
- Галерея lite по-прежнему отдельная группа от обычного GMagpie.
- TouchHelper и Updater работают со «своим» GMagpie: хелпер проверяет живой
  именно GMagpie-мьютекс, Updater ждёт именно GMagpie.
- `FindWindow` по окну масштабирования/хелпера находит только своё окно.

## Что не входит
- Переименование остальных `Magpie_*` классов окон (per-process, на запуск
  не влияют) и прочих строковых констант (логи, папки).
- Конфиги, логи, папка System32\GMagpie, сам portable-Magpie.
- Поведение окна, трея, хоткеев.

## Затронутые файлы
`src/GMagpie/TitleBarControl.xaml`, `src/GMagpie/SettingsPage.xaml`,
`src/Shared/CommonSharedConstants.h`, `src/GMagpie/App.cpp`,
`tests/Run-XeSSFGCaptureSmoke.ps1`, девять `tests/probe_*.ps1` (п.5 решения),
`docs/Interact with Magpie programally.md`,
`docs/以编程方式与 Magpie 交互.md`,
`tests/validate_photo_gallery_source.py`, `HANDOVER.md`.

## Что должно остаться без изменений
Логика `_CheckSingleInstance` (порядок elevated/SHOWME/QUIT, ожидание 10 с),
lite-режим галереи, TouchHelper-протокол по смыслу, Updater-флоу.

## Критерии завершения
- Сборка Release x64; все три exe (GMagpie, TouchHelper, Updater) в пакете.
- `grep` по `src`, `tests` и `docs` (openspec-история исключена): старые GUID
  (`4C416227`, `BD7A3F98`, `E494C456`), старые строковые значения сообщений в
  любой кавычечной форме (`"WM_MAGPIE_SHOWME"`, `'WM_MAGPIE_QUIT'`,
  `L"MagpieScalingChanged"`, `L"MagpieTouchHelper"`) и в markdown-коде
  (`` `MagpieScalingChanged` ``, `` `Window_Magpie_967EB565...` ``), а также
  старый класс окна (`Window_Magpie_967EB565`) не встречаются. Голые имена
  констант `WM_MAGPIE_*` в C++ допустимы — это идентификаторы, не значения;
- Валидатор + `--self-test`, CPU-тесты, ресурсы, state — без FAIL, CJK 0.
- Живой прогон: portable-Magpie и GMagpie запущены одновременно (оба процесса
  живы); второй запуск GMagpie не создаёт третий процесс; запущенный из пакета
  GMagpie `TouchHelper.exe` при живом Magpie не завершается и не блокируется
  чужим мьютексом. Чужие процессы, не запущенные этим прогоном, не останавливаются.
