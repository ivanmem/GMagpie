# План: не апскейлить страницу, если видеопамяти не хватает (с пропуском Deblur)

## Постановка (словами пользователя)
«давай просто не апскейлить в том случае, когда нужно больше видеопамяти, чем свободно»;
«мб Deblur стоит пропускать отдельно если на VSR памяти хватает»; «вроде уже должно
было быть сделано так, что апскейл вообще не выполняется если по какой-то из сторон
уже есть больше или равно ширины экрана пикселей».

## Правильно понял
Перед апскейлом страницы решаем по свободной видеопамяти:
1. Если фото не меньше экрана хотя бы по одной стороне - не апскейлить вообще
   (ни VSR, ни Deblur), состояние «апскейл не нужен», счётчик не красный.
2. Иначе, если на VSR памяти не хватает - не апскейлить, показывать оригинал.
3. Иначе, если на VSR хватает, а на Deblur нет - выполнять только VSR без Deblur.
4. Иначе - обычный VSR + Deblur.
Решение принимается на каждую страницу заново.

## Диагноз

### Симптом
VSR/VSR+Deblur на альбоме с большими фото занимает 11-15 ГБ VRAM за 10 с
(Butterchalk: 11453 МБ VSR, 14719 МБ VSR+Deblur), следующий запуск получает
`E_OUTOFMEMORY` при создании устройства и уходит на WARP.

### Механизм (файл и сущность)
`Renderer::_UpdatePhotoVsrPlan`/`SetPrefetchListener` (предзагрузка) и
`Renderer::_BuildEffects`/`_ResizePhotoEffects` строят VSR под размер страницы без
проверки бюджета; `DeviceResources::_TryCreateD3DDevice` ловит `E_OUTOFMEMORY` уже
после. Свободную память даёт `IDXGIAdapter3::QueryVideoMemoryInfo`
(`DXGI_MEMORY_SEGMENT_GROUP_LOCAL`, `Budget`/`CurrentUsage`); `IDXGIAdapter4` уже есть
в `DeviceResources` (`_graphicsAdapter`).

### Первопричина
Нет предварительной проверки: размер буферов модели определяется размером фото, а
доступный бюджет - нет.

### Исключённые кандидаты
- Утечка за показ: замеры дают плато (1409 МБ ровно; 764-789 МБ на большой папке).
- Уход на WARP - следствие, а не причина.

## Данные для калибровки (замерено)
- Butterchalk: 248 WebP, размеры 426x612 .. 2880x2794 (медиана 1680x1235 = 2,07 МП,
  максимум 8,05 МП); 47/248 страниц уже >= экрана по стороне (экран 3840x2160).
- VRAM: 0,92 МП (Dohna 1280x720): VSR 1864 МБ, VSR+Deblur 2675 МБ;
  8,05 МП: VSR 11453 МБ, VSR+Deblur 14719 МБ.
- Отсюда линейная модель: VSR ~= 0,65 ГБ + 1,35 ГБ/МП; Deblur добавляет
  ~= 0,5 ГБ + 0,35 ГБ/МП. С запасом: VSR = 1 ГБ + 1,6 ГБ/МП,
  Deblur = 1 ГБ + 0,5 ГБ/МП.

## Решение
1. `DeviceResources`:
   - `bool IsSoftwareAdapter() const noexcept` - по `DXGI_ADAPTER_DESC1.Flags &
     DXGI_ADAPTER_FLAG_SOFTWARE` (или vendor Microsoft 0x1414): на WARP нативные
     VSR/Deblur не работают, апскейл не запускаем никогда;
   - `uint64_t AvailableVideoMemory() const noexcept` - `QueryVideoMemoryInfo`
     для LOCAL на `_graphicsAdapter.as<IDXGIAdapter3>()`, насыщающая арифметика
     (`CurrentUsage >= Budget ? 0 : Budget - CurrentUsage`); если `IDXGIAdapter3`
     нет - `UINT64_MAX` (не мешаем показу).
   - Бюджет спрашивается у БЭКЕНДНОГО `DeviceResources` (`Renderer::_backendResources`):
     VSR живёт на нём.
2. Чистые функции в `PhotoBudget.h` (новый include-заголовок, как
   `PhotoPixelComposite.h`):
   - `uint64_t EstimatePhotoUpscaleBytes(width, height, bool withDeblur)` - по
     формуле выше (МП = width*height/1e6), с насыщением; нулевой размер даёт 0
     (ранний выход, интерсепт к пустому кадру не применяется);
   - `enum class PhotoUpscaleDecision { None, VsrOnly, VsrDeblur };`
   - `PhotoUpscaleDecision DecidePhotoUpscale(width, height, screenWidth,
     screenHeight, availableBytes, bool softwareAdapter, bool modelCached)` -
     правила 1-4 выше (правило 1 - существующая логика «не меньше экрана», теперь
     включая Deblur). При `modelCached` дополнительная память почти нулевая:
     VSR разрешается, а Deblur решается по остатку. Кэш спрашивается только для
     ОСНОВНОЙ VSR-стадии через новый публичный запрос
     `RTXVideoDenoiser::IsModelCached(inputWidth, inputHeight, outputWidth, outputHeight, quality)` (ключ модели включает и выходные размеры); Deblur-стадия
     (свой размер и свой ModelKey) считается отдельной загрузкой консервативно.
3. `Renderer` в общей точке `_BuildEffects`, но только при `ScalingWindow::Get().Options().photoSession` (иначе проверка задела бы обычное масштабирование игр чужими для него оценками), и в `_UpdatePhotoVsrPlan`:
   - при `None` VSR/Deblur-стадии не включаются в цепь страницы (как сейчас для
     «фото не меньше экрана»), публикуется `PHOTO_UPSCALE_NOT_NEEDED`;
   - при `VsrOnly` deblur-стадия не вставляется (сейчас вставляется всегда для
     `VSR_DEBLUR_ID`), публикуется APPLIED после обычного VSR;
   - лог с цифрами: «апскейл страницы пропущен: нужно X МБ, свободно Y МБ» или
     «Deblur пропущен: нужно X МБ, свободно Y МБ».
4. Предзагрузка (`SetPrefetchListener` -> `RTXVideoDenoiser::Preload`) проверяет
   тот же бюджет до загрузки модели: не хватает - предзагрузка пропускается с
   логом (иначе OOM случается до показа страницы).
5. Проверка на каждую страницу: память освободилась - апскейл снова работает.
6. Настройка не нужна: это защита, а не новая функция.

## Инварианты (что не меняется)
- При достаточной памяти показ и апскейл как сейчас.
- Ручное листание, интервал, окно настроек, счётчик не меняются.
- `NOT_NEEDED` уже поддерживается строкой состояния и ожиданием автоперехода.
- Заголовки фото-цепи и её контракты не трогаются.

## Что не входит
- Динамическое уменьшение входа VSR (downscale перед моделью).
- Освобождение модели между страницами сверх существующего кэша.
- Приватные кучи NGX/D3D/драйверов: бюджет DXGI видит только то, что он видит.
- Точный расход модели: оценка калибрована по двум точкам и взята с запасом.

## Затронутые файлы
`src/GMagpie.Core/DeviceResources.cpp/.h`; `src/GMagpie.Core/Renderer.cpp/.h`;
`src/GMagpie.Core/RTXVideoDenoiser.h/.cpp` (публичный запрос кэша основной модели);
новый `src/GMagpie.Core/include/PhotoBudget.h` (регистрируется в
`GMagpie.Core.vcxproj/.filters`); `tests/PhotoGalleryTests.cpp` и
`tests/prepare_photo_gallery_test.py`; `tests/validate_photo_gallery_source.py`;
`tests/Run-PhotoGalleryTests.ps1` (include-путь).

## Что должно остаться без изменений
Фото-цепь и её контракты, VSR ABI, z-порядок, сохранение апскейлера, диагностика кучи.

## Критерии завершения
- Сборка Release x64.
- CPU-тесты `EstimatePhotoUpscaleBytes` (монотонность, нулевые размеры, насыщение;
  8 МП с Deblur > 12 ГБ, 720p в пределах 4 ГБ) и `DecidePhotoUpscale` (правило
  экрана, softwareAdapter -> None, границы бюджета, Deblur отдельно).
- Живой прогон на альбоме с большими фото: при нехватке VSR не стартует (или
  Deblur пропускается), оригинал показан, процесс не падает и не уходит на WARP,
  в логе причина с цифрами. Второй кейс: памяти достаточно - апскейл работает как
  раньше.
- Валидатор: проверка бюджета стоит до запуска модели и в предзагрузке; при
  решении None нет VSR-стадии.
- `tests/Run-PhotoGalleryTests.ps1`, валидатор и `--self-test`, ресурсы, state,
  consistency - без FAIL, CJK 0.
