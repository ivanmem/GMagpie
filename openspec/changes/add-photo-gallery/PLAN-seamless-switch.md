# План: бесшовная смена апскейлера в галерее

> Статус: ПРИНЯТ аудитором (круг 11, сессия `ses_d9e0cde90ffemOmZLVP8Q1b10a`).
> Реализация проверена и ПРИНЯТА аудитом решения (круг 15).

## Постановка (словами пользователя)
«При смене режимов я бы не хотел чтобы картинка исчезала. Это мерцание лишнее. Хочу
просто видеть смену картинки на новый вариант, без промежуточных дёрганий.»

## Правильно понял
Смена апскейлера в меню галереи не должна приводить к пропаданию изображения: пока
строится новая цепь эффектов, на экране остаётся последний показанный кадр, затем он
заменяется новым. Это исправление мерцания существующего поведения, поэтому отдельной
настройки с `default false` не заводим (правило AGENTS.md относится к новым функциям;
здесь новой возможности нет).

## Диагноз
Симптом: при выборе другого апскейлера картинка исчезает на ~2 с и возвращается с
переходом «оригинал -> апскейл».
Механизм (подтверждён кодом): `GalleryService::_ApplyUpscaler` (GalleryService.cpp:841-903)
-> `ScalingService::RestartPhotoEffects` (ScalingService.cpp:1164-1173) ->
`ScalingRuntime::RestartWithEffectParameters` (ScalingRuntime.cpp:386-440, исполнение на
dispatcher-потоке) -> `ScalingWindow::RestartWithEffectParameters`
(ScalingWindow.cpp:1461-1511) -> полный `Destroy()` (ScalingWindow.cpp:867-873,
`DestroyWindow` на 871) -> `Start()` (ScalingWindow.cpp:747-843) -> `_StartImpl`
(ScalingWindow.cpp:201) -> `_InitializeRenderer` (570-576). Окно создаётся без
`WS_VISIBLE` и показывается только на первом present (`_CompleteFrontendRender`,
ScalingWindow.cpp:1231-1257), поэтому между `DestroyWindow` и первым present виден
рабочий стол.
Первопричина: смена параметров цепи реализована как полный перезапуск выходной сессии
(включая уничтожение окна и презентера), а не как пересборка цепи на живой сессии.
Замер (bin\x64\Release\logs\magpie.log, смена run 3->4, 00:29:15): `_BeginDestroy`
15.086 -> загрузка VSR-модели 15.321-17.172 («1850 мс») -> первая фронтенд-страница
17.229 -> `Scaling output shown` 17.236; итого ~2,1 с без картинки. Модель
`1542x1345` была в кэше до безусловного освобождения кэша при остановке сессии
(эта правка в рабочем дереве уже удалена; от `E_OUTOFMEMORY` остаётся retry в
`DeviceResources::_TryCreateD3DDevice`, DeviceResources.cpp:241-249).
Исключённые кандидаты: медленный декод фото (оригинал появляется за 0,1-0,2 с),
пересоздание D3D-устройства (десятки мс), сам VSR-эффект (Draw успешен) - провал
формируется ожиданием загрузки модели и созданием нового окна.
Важный факт для решения: пересборка цепи фото-сессии на живой сессии уже существует и
работает при смене страницы/размера (`_photoRebindPending` -> `_ResizeEffects` ->
`_ResizePhotoEffects`, Renderer.cpp:6715-6730, 4900-4903, 5141-5238).

## Инварианты: что должно остаться без изменений
- Первая страница альбома показывается как сейчас; `RequestPhoto(_playlist[_index])`
  после смены сохраняет текущую страницу (GalleryService.cpp:889-894), номер страницы
  не сбрасывается (фото-zoom/pan в коде нет - проверять нечего).
- Performance-настройки не переприменяются: мягкий путь допустим только если переданный
  `SessionPerformanceSettings` (frameRefresh, rtssContentSync, gpuPriority, cpuPriority,
  publicationBufferMode, duplicateFrameDetectionMode) равен применённым; иначе -
  прежний полный перезапуск. Презентер не пересоздаётся и не перенастраивается.
- Производный HDR-план не меняется: новые эффекты должны давать те же компоненты,
  что ЖИВОЙ `_runtimeHdrComponents` (Renderer.cpp:6904; пересчёт - 4745-4759), а не
  только `_options.hdrComponents` (построение - ScalingWindow.cpp:769-802): они могут
  разойтись. Иначе - прежний полный перезапуск.
- Compare: `_passThroughRequested/_isPassThroughActive` (Renderer.h:588-589) не входят
  в `OverlaySessionState` (ScalingOptions.h:228-245) и сейчас теряются при перезапуске;
  в мягком пути Renderer жив, поэтому сброс делается явно
  `Renderer::SetPassThroughActive(false)` (Renderer.cpp:3899-3900) - поведение
  «сбрасывается» сохраняется. Проверка: инвариант исходников в валидаторе + шаг зонда.
- Удаление во время смены, «Продолжить», предзагрузка, автосохранение состояния -
  работают как сейчас. Проверка: `TestPhotoDeleteIndex` (PhotoGalleryTests.cpp:313-325)
  и `tests/Run-PhotoGalleryTests.ps1` плюс шаг зонда: VK_DELETE во время смены удаляет
  ровно одно фото и показывает соседнее без падения.
- Обычное (не фото) масштабирование и параметрические перезапуски настроек не меняются:
  мягкий режим включается только явным флагом `softRestart` из
  `GalleryService::_ApplyUpscaler`; общий путь остаётся `Destroy()`+`Start()`.
- Лёгкий экземпляр галереи сосуществует с основным: мягкий путь не создаёт окон и не
  вызывает `FindWindow`; проверка - `tests/probe_magpie_gallery_coexistence.ps1`.
- `_FinishDestroy` (ScalingWindow.cpp:2291-2351) и retirement-путь
  (ScalingWindowRetirement.h) не меняются и в мягком пути не участвуют.
- `_sessionLifetime` не останавливается мягким путём: ни `RequestStop()`, ни
  `_deferBackendRetirement = true`.

## Риски
- Перестройка цепи на живом бэкенде: при неудаче `_BuildEffects`/`_CreateSharedTexture`
  новые кадры не публикуются; старый presented buffer остаётся на экране, а fallback на
  полный перезапуск (с мерцанием) - аварийный.
- Зависание бэкенда: таймаут ожидания не должен приводить к `Destroy()`, иначе
  destruction-путь повиснет на join; при таймауте сессия остаётся живой с последним
  кадром, пользователь может повторить смену. Запоздавшая задача не зачитывается
  следующей попыткой: `_photoChainRebuildPending` держится до её scope_exit, а новая
  попытка при выставленном флаге не сбрасывает событие.
- NGX/DLSSNR-сессии: `_ResizePhotoEffects` уже дренирует и освобождает потребителей
  (:5190-5191); при частичной перестройке возможен NGX-фолт.
- Блокировка dispatcher-потока на время перестройки (~1,85 с загрузки модели):
  существующий полный перезапуск блокирует не меньше, регрессии нет.
- Нехватка видеопамяти: retry в `DeviceResources::_TryCreateD3DDevice` освобождает кэш
  моделей, и загрузка 1,85 с возвращается - допустимо только в аварийном случае.
- Окклюзия/минимизация окна вывода: DWM может не сохранять кадр для полностью скрытого
  окна; проверяется зондом.
- Заморозка кадра на время загрузки модели: пользователь увидит неподвижное
  изображение, а не пропадание; это соответствует «без промежуточных дёрганий».

## Решение
Мягкий перезапуск = **пересборка цепи эффектов на живой сессии через существующий
in-place путь фото-сессии**. Окно вывода, презентер, swapchain, фронтенд-устройство,
бэкенд-поток, `_sessionLifetime`, `_backendResources`, `_backendDescriptorStore`,
`_frameSource`, `CursorManager`, touch holes и owner coordination не уничтожаются и не
пересоздаются. Неизвестного «гаснет ли окно» нет: swapchain не уничтожается, DWM держит
последний presented buffer до первого нового present.

1. Вход и изоляция. Новый `ScalingWindow::SoftRestartWithEffectParameters(effects)`
   вызывается из существующего `RestartWithEffectParameters` (ScalingWindow.cpp:1461)
   только при явном флаге `softRestart` из `GalleryService::_ApplyUpscaler`
   (GalleryService.cpp:841-903), переданном через
   `ScalingService::RestartPhotoEffects` (ScalingService.cpp:1164-1173) и
   `ScalingRuntime::RestartWithEffectParameters` (ScalingRuntime.cpp:386-440), и при
   предусловиях: `_options.photoSession`, `_renderer`, `Handle()`,
   `!_retirement.Pending()`, `!_isDestroying`, `!HasHeldParameterInput()`, нет активной
   генерации кадров, performance равен применённым, живой HDR-план
   (`_runtimeHdrComponents`) не меняется. Иначе -
   прежний `Destroy()`+`Start()`.
2. Мягкий путь не вызывает `Start`/`_StartImpl`/`Destroy`/`_FinishDestroy`: guard'ы
   `assert(!Handle())` (ScalingWindow.cpp:753), retirement
   (ScalingWindowRetirement.h:21-26), `FindWindow` (:261-264) и оконные ветки
   (:433/:463/:501/:630) не участвуют. `_options.effects` и `parameterSession->Desired`
   обновляются блоком как в :1491-1508 (только эффекты; performance не переприменяется).
3. `Renderer::RebuildPhotoChain(std::vector<EffectOption>&& effects)` - новый вход на
   dispatcher-потоке. Одна перестройка за раз: атомарный `_photoChainRebuildPending`
   проверяется и выставляется на dispatcher; если уже выставлен - лог и false БЕЗ
   `ResetEvent`, но заявка НЕ теряется: последние эффекты сохраняются в
   `_pendingSoftRestart` (по образцу `_pendingManualParameterRestart`) и запускаются
   после завершения текущей, промежуточные отбрасываются - подсветка меню и цепь
   сходятся на последнем выборе. `_pendingSoftRestart` живёт в ScalingWindow (фронтенд),
   не в Renderer: при fallback она подменяет payload `effects` обычного
   `RestartWithEffectParameters` и сбрасывается сразу после подмены - поэтому последний
   выбор не теряется (применение ДО `Destroy()` не работает: полный путь после Destroy
   перезаписывает `_options.effects`, ScalingWindow.cpp:1491). При завершении сессии она
   сбрасывается вместе с `_pendingManualParameterRestart`
   (CleanAfterSrcRepositioned, :1519). Dispatcher-side scope_exit снимает флаг, если задача
   НЕ передана лямбде (`handedOff`), поэтому отказ `ResetEvent`/`TryEnqueue` не оставляет
   флаг навсегда; лямбда снимает флаг в своём scope_exit. Dispatcher делает только
   `ResetEvent(_backendTexturesReadyEvent)` (как :3681) и
   `_backendThreadDispatcher.TryEnqueue` (как :3687); ВСЕ записи полей фото-цепочки
   выполняются внутри лямбды на бэкенд-потоке (сегодня они принадлежат только ему:
   `_photoEffectOptionsAll`, `_photoEffectDescsAll`, `_photoChainSource`,
   `_photoChainTextureSerial`, `_photoPrefetchListenerSet`, `_photoChainFullRebuild`).
   В лямбде: сброс кадрового состояния (:3695-3701), `_photoEffectOptionsAll =
   std::move(effects)`, `_photoChainSource = {}`, `_photoChainTextureSerial = 0`,
   `_photoChainFullRebuild = true`, `_runtimeEffectOptions = _photoEffectOptionsAll`.
   Конец лямбды упорядочен: сначала снимается `_photoChainRebuildPending`, затем
   записывается исход в атомарный `_photoChainLateOutcome` («сериал запроса + исход»),
   затем SetEvent и PostMessage(`WM_FRONTEND_RENDER`). Ожидание фронтенда принимает
   событие только если исход несёт ЕГО сериал; иначе `ResetEvent` и продолжение
   ожидания - запоздавшее событие прошлой задачи не зачитывается, а
   `_pendingSoftRestart` применяется уже при снятом флаге. Исход потребляется
   одноразово через `exchange(0)` на ЛЮБОМ пути - и в синхронной ветке (после
   успеха/провала ожидания), и в обработчике `WM_FRONTEND_RENDER` в ScalingWindow
   (ScalingRuntime.cpp:575-581), который сверяет сериал с текущим запросом и проверяет
   `Handle()`/`RunId()` (сессия могла смениться); после обработки текущий сериал
   обнуляется, поэтому повторное сообщение не обработает исход второй раз. Если фронтенд уже ушёл по таймауту:
   успех - открыть общие текстуры (`_OpenFrontendSharedTextures`) и `_UpdateDestRect`
   (отказ открытия -> полный перезапуск, как в синхронной ветке); провал - полный
   перезапуск (или `Stop`, если и он не удался).
   `_ResizePhotoEffects` (5141-5238) в самом начале проверяет
   `if (_photoChainFullRebuild) return _RebuildPhotoChainFull();` - ДО shortcut
   (:5164-5175) и ДО расчёта `keep` по старым descs (:5159), поэтому старая цепь не
   может быть возвращена, а `_runtimeEffectOptions` не урезается по старым descs.
   `_RebuildPhotoChainFull`:
   а) дренаж/освобождение NGX (:5190-5191), очистка
      `_effectDrawers/_effectFrameStates/_effectOutputFrames` (:5192-5194);
   б) `_BuildEffects()` (:5196). В его фото-блоке (4205-4229) условие расширяется до
      `_photoEffectOptionsAll.empty() || _photoChainFullRebuild`: при полной перестройке
      список НЕ перезаписывается старым; после компиляции полного списка
      `_photoEffectDescsAll = _effectDescs` (ПОЛНЫЙ список), считается
      `keep = CalcPhotoEffectStages(...)`, `_photoChainSource/Serial` обновляются сразу
      (как :4221-4222), и `_photoChainFullRebuild` сбрасывается БЕЗУСЛОВНО до
      `if (keep < size)`. При `keep < size` `_runtimeEffectOptions.resize(keep)` и
      `return _BuildEffects()`: рекурсия уже не входит в фото-блок (флаг снят, список
      непуст) и не перезаписывает `_photoEffectDescsAll` (усечён только `_effectDescs`);
   в) после финальной сборки `_photoPrefetchListenerSet = false` и
      `_UpdatePhotoVsrPlan()` вызывается по полным descs; `_overlayDrawer.UpdateAfterActiveEffectsChanged()`
      (:5203), профайлер (:5204-5209), `parameterSession->Applied(_runtimeEffectOptions)`
      (как в `_InitBackend`, :6905);
   г) `_CreateSharedTexture(outputTexture)`, `_BackendRender(...)` (:3709-3718) и
      `_NotifyBackendTexturesReady(true)`; при ошибке - `_NotifyBackendTexturesReady(false)`
      без `RequestStop` и без `_deferBackendRetirement`.
   Д) фронтенд ждёт СОФТ-вариантом `_WaitForBackendTextures` (416-427) БЕЗ
      `_deferBackendRetirement = true` и `_sessionLifetime->RequestStop()` (только
      запись `_backendHandshakeFailure` в лог); при успехе - `_OpenFrontendSharedTextures()`
      (:3729), `_UpdateDestRect()` (как :6729). `stopResize` из `OnResize` (3648) не
      используется: ошибки `ResetEvent`/диспетчера логируются и возвращают false без
      остановки сессии. Отказ `_OpenFrontendSharedTextures` (он уже освободил фронтенд-текстуры,
      :1064-1092, и мог упасть на открытии fence'ов, :1104/:1115/:1122) трактуется как
      «сборка не удалась»: бэкенд свободен, поэтому выполняется полный перезапуск.
   Сознательно НЕ повторяются: пересоздание `_backendResources`/`_backendDescriptorStore`/
   `_frameSource` (`_InitBackend`, Renderer.cpp:6879-6963), перезапуск бэкенд-потока,
   `_sessionLifetime->RequestStop()` (ScalingSessionLifetime.h:11-14) и
   `_presenter->OnResize()`.
4. Compare: `SetPassThroughActive(false)` (Renderer.cpp:3899-3900) до перестройки; если
   Compare был включён, пишется строка лога для проверки.
5. Путь ошибки (state machine):
   - предусловия не выполнены -> обычный полный перезапуск (текущий код);
   - `_photoChainRebuildPending` уже выставлен -> заявка сохраняется в
     `_pendingSoftRestart` (последняя побеждает) и применяется после завершения текущей;
     сессия и экран не меняются, `ResetEvent` не трогается;
   - отказ `ResetEvent`/диспетчера (задача ещё не запущена) -> лог и false, флаг снят
     dispatcher-side scope_exit, сессия не меняется;
   - сборка вернула false (бэкенд уже свободен) -> лог
     `Soft restart failed, falling back to full restart`; если есть
     `_pendingSoftRestart`, она подменяет payload `effects` вызова обычного
     `RestartWithEffectParameters` и сбрасывается, затем `Destroy()`+`Start()`.
     Честно: fallback уничтожает окно и может дать исходное мерцание - он аварийный,
     не штатный;
   - таймаут ожидания (бэкенд может быть ещё занят) -> НЕ вызывать `Destroy()`
     (join мог бы повиснуть), показать ошибку и оставить сессию с последним кадром;
     таймаут 30 с: штатная загрузка модели 1,85 с, resize-путь ждёт до 20 с для
     NVIDIA VFX, 30 с - запас, и таймаут остаётся аварийным путём;
     `_photoChainRebuildPending` остаётся выставленным до конца задачи, повторная
     попытка не начнётся раньше и не зачтёт чужой SetEvent; поздний исход задачи
     обрабатывается на фронтенде по `_photoChainLateOutcome` (см. п.3): успех -
     открыть текстуры (отказ -> полный перезапуск), провал - полный перезапуск или
     `Stop`; после этого применяется `_pendingSoftRestart`, если он есть;
   - `_OpenFrontendSharedTextures` вернул false (бэкенд уже свободен) -> полный
     перезапуск, как при неудачной сборке;
   - не удался и полный перезапуск -> `Stop` с отчётом об ошибке (:822-839).
   Две быстрые смены подряд: первая перестраивается, вторая ждёт в `_pendingSoftRestart`
   и применяется после неё (заявка сбрасывается сразу после запуска следующей
   перестройки) - итоговая цепь соответствует последнему выбору, окно
   детерминированного отбрасывания не больше одной перестройки.
6. Варианты A (снимок в «оригинал») и C (два окна) отвергнуты: A не сокращает провал до
   первого present и ломает Compare/процент; C невозможен из-за singleton ScalingWindow
   и `FindWindow`-guard.

## Известный P1 (не входит)
Рассинхрон `_cyclePos`/подсветки при частых нажатиях (HANDOVER.md, P1): смена заявок
сериализуется по `_restartSerial`, промежуточные отбрасываются (ScalingRuntime.cpp:395-413).
План его не чинит и не ухудшает.

## Затронутые файлы
`src/GMagpie.Core/ScalingWindow.cpp/.h`, `src/GMagpie.Core/Renderer.cpp/.h`,
`src/GMagpie.Core/ScalingRuntime.cpp`, `src/GMagpie.Core/include/ScalingRuntime.h`,
`src/GMagpie/ScalingService.cpp/.h`, `src/GMagpie/GalleryService.cpp`,
`tests/validate_photo_gallery_source.py`,
`tests/probe_photo_gallery_switchgap.ps1` (доработка сценария и вердикта),
spec delta `openspec/changes/add-photo-gallery/specs/photo-gallery/spec.md`
(новое требование: смена апскейлера без пропадания изображения).

## Проверка и критерии завершения
- Сборка: `MSBuild GMagpie.slnx /p:Configuration=Release /p:Platform=x64 /p:EnableRTXVideoDenoise=true`.
- `py -3 -B tests\validate_photo_gallery_source.py` и `--self-test`; новые инварианты:
  мягкий путь не содержит `DestroyWindow`/`CreateWindowEx`/`Start(`/`_StartImpl`/
  `_FinishDestroy`; флаг `softRestart` выставляется только в
  `GalleryService::_ApplyUpscaler`; в мягком пути вызывается
  `SetPassThroughActive(false)`; нет `_retirement`, `RequestStop` и
  `_deferBackendRetirement`; `_presenter` не сбрасывается; после перестройки вызывается
  `parameterSession->Applied(`; ветка `_photoChainFullRebuild` в `_ResizePhotoEffects`
  стоит до shortcut и `CalcPhotoEffectStages`; `_photoChainRebuildPending` снимается и в
  dispatcher-side scope_exit при отказе enqueue, и в конце лямбды ДО записи исхода и
  SetEvent;
  `_photoChainSource/Serial` обновляются до ветки `keep < size`; `_photoChainFullRebuild`
  сбрасывается безусловно; `_photoChainLateOutcome` объявлен atomic и потребляется через
  `exchange` на любом пути (включая синхронную ветку) с обнулением текущего сериала;
  в fallback `_pendingSoftRestart` подменяет payload `effects` и сбрасывается.
- `tests/Run-PhotoGalleryTests.ps1`, `py -3 -B -X utf8 tests/consistency/run.py`.
- Зонд `tests/probe_photo_gallery_switchgap.ps1` (опрос раз в 100 мс + захват; сейчас
  вердикт только по второй смене, строки 158-170, метрика - красные пиксели, :50-68)
  дорабатывается:
  (а) судит КАЖДУЮ смену;
  (б) маркеры: «смена апскейлера запрошена» и «цепь готова» (и в синхронном, и в позднем
      исходе) плюс «Фото: оригинал страницы N на экране» - после фактической отрисовки
      (`_WaitPhotoOriginalDrawn`, точки сохранения `_photoOriginalOnScreenPage`), а не
      при взятии оригинала (`_TakePhotoOriginal`) и не в `_NotifyPhotoUpscaleStateShown`:
      они не означают показ. Зонд читает лог тестового экземпляра и требует: между
      запросом и готовностью НЕТ строки «оригинал ... на экране»;
  (в) Compare зондом не проверяется: лёгкий экземпляр (`--gallery`) не регистрирует
      глобальные шорткаты (ShortcutService не инициализируется, App.cpp), поэтому Compare
      нечем включить; сброс Compare покрыт инвариантом исходников (мягкий путь вызывает
      `SetPassThroughActive(false)`);
  (г) шаг удаления: VK_DELETE во время смены - ровно одно фото удалено, показано
      соседнее, без падения;
  (д) НИ ОДНОГО пустого сэмпла кадра. До правки фиксируется красное число пустых
      сэмплов, после - ноль.
  Субкадровое мерцание зондом не измеряется, но пустой кадр не может быть представлен:
  swapchain не пересоздаётся, а `original -> upscale` ловится маркером (б); это же
  проверяют инварианты исходников.
- `tests/probe_photo_gallery_black.ps1`, `probe_photo_gallery_flash.ps1`,
  `probe_magpie_gallery_coexistence.ps1` - без регрессий.
- Живой прогон пользователя: смена режима не гасит картинку.
План считается выполненным, когда доработанный зонд не видит ни одного пустого сэмпла
при смене режима, не видит перехода через оригинал, инварианты исходников проходят и
все перечисленные проверки зелёные.
