# План: Anime4K GAN x3 L в вариантах апскейла галереи

## Постановка (словами пользователя)
«Добавь Anime 4k в варианты апскейла». Уточнения: в Anime4K много вариантов —
выбран `Anime4K\Anime4K_Upscale_GAN_x3_L` (один эффект, 8 проходов,
фиксированный выход 3×), в API имя `upscaler=anime`.

## Правильно понял
1. В списке апскейлеров галереи (Num6 и правый клик по фото) появляется строка
   Anime4K GAN x3 L — после ACNet, перед RTX VSR.
2. Выбор применяется как остальные: перегружает цепь, тост с именем, выбор
   сохраняется в `GalleryUpscaler` и восстанавливается при следующем запуске.
3. В локальном API `POST /upscale` с `"upscaler":"anime"` выбирает тот же
   эффект; пустое имя по-прежнему идёт авто-выбором, остальные имена не меняются.
4. Эффект в списке только если `EffectsService::GetEffect` его реально нашёл
   (как для всех кандидатов), поэтому в сборке без эффекта строка пропускается
   с логом, а не ломает показ.
5. На фото, где 3× входа Anime4K-стадии уже не влезает в предел стороны
   текстуры цепи (8192), апскейл НЕ применяется: показывается оригинал с
   записью в лог. Размер входа стадии считается проходом по дескрипторам от
   размера источника (как в `CalcPhotoEffectStages`), а не как «3× источника»:
   Anime4K может стоять в цепи профиля не первым. Причина: у эффекта кратность
   заложена в UV, а предохранитель `EffectDrawer` пропорционально сжимает
   выходной размер — картинка съедет и обрежется (тот же класс дефекта, что в
   журнале 7.11). Лучше оригинал, чем искажённый кадр; это согласуется с уже
   существующим «не апскейлить, если не влезает в память».

## Инварианты
- `UPSCALER_CANDIDATES` остаётся единственным источником цикла: порядок прочих
  строк (ACNet, VSR, VSR+Deblur, Nearest) не меняется; Anime4K добавляется
  строкой между ACNet и VSR, а не заменой. `Nearest` остаётся последним.
- Anime4K x3 имеет фиксированную кратность 3×: `CanScale()==false` →
  `scalingType = Normal`, до кадра доводит нормализующая стадия (тот же путь,
  что у ACNet). Ветку Fit/Normal не трогаю.
- `_EnsureUpscalerSnapshot` (erase первого эффекта профиля, `_cyclePos = -1`) и
  семантика `-1` = «оригинал профиля» не меняются.
- `_MapApiUpscaler`: неизвестное имя → -2 (400), отсутствующий эффект → -3
  (503), `original` → -1 — как сейчас.
- Белый список `knownUpscalers` в `GalleryApiServer.cpp` остаётся гейтом:
  добавляется ровно `anime`; прочие значения и коды ошибок не меняются.
- Правило «фото не меньше экрана не апскейлить» и VRAM-бюджет не меняются;
  новый guard по пределу текстуры срабатывает раньше бюджетного решения и
  только когда Anime4K x3 реально стоит в активных стадиях.
- Guard считает размер именно на входе Anime4K-стадии: проход по первым `keep`
  эффектам через `EffectDrawer::CalcOutputSize`; если дескрипторы недоступны
  (размеры непредсказуемы), guard не срабатывает — как и `CalcPhotoEffectStages`
  в этом случае оставляет все стадии.
- Один предел 8192 и один id Anime4K на всё дерево: `PHOTO_CHAIN_TEXTURE_LIMIT`
  и `ANIME4K_GAN_X3_ID` в `PhotoBudget.h`; `Renderer.cpp` и `EffectDrawer.cpp`
  используют общий предел вместо своих литералов, `GalleryService.cpp` — общий id.

## Затронутые файлы
- `src/GMagpie/GalleryService.cpp`:
  - `ANIME4K_GAN_X3_ID` из `PhotoBudget.h` (одно имя на всё дерево),
    строка в `UPSCALER_CANDIDATES` после ACNet;
  - `UpscalerDisplayName`: точный id → «Anime4K GAN x3 L» (короткое брендовое
    имя, как «RTX VSR»; не переводится — это название продукта, полное имя в
    каталоге эффектов «Anime4K Upscale GAN x3 L» слишком длинное для меню);
  - `_MapApiUpscaler`: `anime` → `findCycle(ANIME4K_GAN_X3_ID)`;
  - комментарий 144–152: перечислить Anime4K среди оставшихся в меню.
- `src/GMagpie/GalleryApiServer.cpp`: `knownUpscalers` + `"anime"`.
- `src/GMagpie.Core/include/PhotoBudget.h`: `PHOTO_CHAIN_TEXTURE_LIMIT = 8192`,
  `ANIME4K_GAN_X3_ID = "Anime4K\\Anime4K_Upscale_GAN_x3_L"` и
  `FixedUpscaleExceedsChainLimit(width, height, multiplier)` (чистая функция,
  без GPU).
- `src/GMagpie.Core/Renderer.cpp`: в `_BudgetLimitedStages` до бюджетного
  решения — проход по первым `keep` эффектам через `EffectDrawer::CalcOutputSize`;
  если на входе Anime4K-стадии 3× превышает предел, вернуть 0 (оригинал) с
  info-логом. Локальный `MAX_CHAIN_TEXTURE_DIM` заменяется на общий
  `PHOTO_CHAIN_TEXTURE_LIMIT`.
- `src/GMagpie.Core/EffectDrawer.cpp`: `MAX_PHOTO_EFFECT_TEXTURE_DIM`
  заменяется на общий `PHOTO_CHAIN_TEXTURE_LIMIT` (третьей копии 8192 не
  остаётся).
- `tests/PhotoGalleryTests.cpp`: проверки `FixedUpscaleExceedsChainLimit`
  (граница: 2730×1000 проходит, 2731×1000 нет; 0-размер; портретная сторона).
- `tests/validate_photo_gallery_source.py`: три проверки с отдельными записями
  в `REGRESSIONS` (механизм: один ключ = одна проверка и один файл):
  `anime4k-in-upscaler-cycle` (id в `UPSCALER_CANDIDATES` и ветка `anime` в
  `_MapApiUpscaler`), `anime-in-api-whitelist` (`"anime"` в `knownUpscalers`,
  `GalleryApiServer.cpp`), `anime4k-chain-limit-guard`
  (`FixedUpscaleExceedsChainLimit(` в теле `_BudgetLimitedStages` до
  `DecidePhotoUpscale(`, `Renderer.cpp`).
- `openspec/changes/add-photo-gallery/specs/photo-gallery/spec.md`: цикл меню
  `ACNet → Anime4K GAN x3 L → RTX VSR → RTX VSR + Deblur → Pixelated` и
  требование/сценарий фолбэка: при 3× сверх предела текстуры страница
  показывается без апскейла (оригинал) с записью в лог.
- `README.md`: `anime` в списке значений `upscaler`.
- `openspec/changes/add-photo-gallery/HANDOVER.md`: запись решения/проверок.
- `bin\x64\Release`: обновить сборкой Release x64.

## Критерии завершения
- Release x64 собирается (MSBuild), `bin\x64\Release` обновлён.
- `validate_photo_gallery_source.py` и `--self-test` зелёные (все три новые
  регрессии ловятся); resources/state без регрессий; CPU-тесты
  `PhotoGalleryTests` зелёные.
- Живой тест: в меню есть Anime4K GAN x3 L, выбор применяется (тост/лог,
  страница показывается, счётчик не краснеет); после перезапуска выбор
  восстановлен; API: `anime` → 200 с картинкой, неизвестное имя → 400,
  `original` → 200. Граница guard: на странице с 3× ≤ предела (например,
  2600×1800) апскейл применяется; на странице с 3× > предела (например,
  2800×1000) в логе строка о пропуске Anime4K x3 и показывается оригинал без
  обрезки.
- Новых персональных путей в дереве нет.

## Что не входит
- Другие варианты Anime4K (S/L/UL/VL, Denoise, 3D, GAN x2) — только GAN x3 L.
- Переработка VRAM-бюджета под не-VSR апскейлеры (существующее ограничение:
  бюджет считает память по VSR-оценке для любого выбранного апскейлера).
- Capability-гейтинг FP16: как и у существующих эффектов, доступность
  ограничивается только наличием эффекта.
- Чистка уже существующего расхождения `_MapApiUpscaler` (алиасы `pixel`,
  `nearest`, `vsr+deblur`), которые HTTP-белый список не пропускает.
- Изменения контракта API, UI настроек, сборки инструментов.

## Что должно остаться без изменений
- Поведение ACNet / VSR / VSR+Deblur / Nearest / «оригинал профиля».
- Авто-выбор апскейлера на старте (`ChooseUpscalerIndex`) и дедуп профильного
  эффекта.
- Скрытая API-сессия, отмена по дисконнекту, порт и его перезапуск.
- Формат сохранённого выбора `GalleryUpscaler` (строка id эффекта).
