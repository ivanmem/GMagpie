"""Check the photo-gallery source invariants that no CPU test can execute.

These are the fixes that need a window, a device or a second process to happen:
the always-appended normalizing pass, the empty effect chain, keys and the wheel
belonging to the slideshow only while it is in the foreground, not restarting the
app after a photo session. Reading the shipped source is what a review would do;
it runs offline and changes nothing.

--self-test re-introduces each old defect in memory and requires the check that
catches it to fail, so the script cannot become a rubber stamp.
"""
import re
import sys

_REPO = __import__("pathlib").Path(__file__).resolve().parents[1]
SRC = _REPO / "src"

failures = []


def text(relative):
    source = (SRC / relative).read_text(encoding="utf-8-sig")
    for old, new in _PATCHES.get(relative, ()):
        source = source.replace(old, new)
    return source


_PATCHES = {}


def body(source, signature):
    """The text of one function, from its signature to its closing brace."""
    start = source.index(signature)
    depth = 0
    for i in range(source.index("{", start), len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[start:i + 1]
    raise AssertionError(f"unbalanced braces in {signature}")


def guarded_by(code, call, guard, window=420):
    """Every call site must be preceded by the guard inside its own if-condition."""
    sites = [m.start() for m in re.finditer(re.escape(call), code)]
    return bool(sites) and all(guard in code[max(0, i - window):i] for i in sites)


def check(name, condition, detail):
    if not condition:
        failures.append(f"{name}: {detail}")


def run_checks():
    """All invariants. Kept free of side effects so --self-test can rerun them."""
    del failures[:]

    # --- Renderer: every photo session ends with a pass at renderer size -----
    renderer = text("GMagpie.Core/Renderer.cpp")
    should_append = body(renderer, "bool Renderer::_ShouldAppendBicubic(")
    check("always-normalize", "if (options.photoSession)" in should_append,
          "photo sessions must return true before anything can return false: the "
          "presentation textures exist only at the size the chain had at session start")
    if "if (options.photoSession)" in should_append:
        # Ничего, что может вернуть false, не должно стоять раньше фото-проверки:
        # иначе путь с upscaleMode=0 выходит раньше, чем мы что-то решили про фото
        after_options = should_append[
            should_append.index("ScalingOptions& options = ScalingWindow::Get().Options();"):]
        photo_at = after_options.index("if (options.photoSession) {")
        check("always-normalize-first",
              "return" not in after_options[:photo_at],
              "the photo-session check must come first: with Nvidia VFX upscaleMode=0 the "
              "Nvidia path returns false, the chain ends at an arbitrary size, and every "
              "CopyResource into the presentation texture fails")

    backend = body(renderer, "void Renderer::_BackendThreadProc() noexcept")
    check("stage-count-is-predicted",
          "CalcPhotoEffectStages(" in body(renderer, "ID3D11Texture2D* Renderer::_ResizePhotoEffects("),
          "the number of stages must come from the tested prediction function, not a copy of it")
    check("empty-chain-guard",
          re.search(r"_effectDrawers\.empty\(\)\s*\n\s*\?\s*_frameSource->GetPipelineTexture\(\)",
                    backend) is not None,
          "an empty effect chain (a photo not smaller than the screen) must publish the "
          "pipeline texture instead of back() on an empty vector")

    switch_block = backend[backend.index("std::exchange(_photoRebindPending, false)"):][:1200]
    check("photo-switch-rebind",
          "_ResizeEffects()" in switch_block and "_UpdateDestRect()" in switch_block
          and switch_block.index("_ResizeEffects()") < switch_block.index("_UpdateDestRect()"),
          "on a photo switch the effect chain and the destination rectangle must both be "
          "rebuilt, in that order: the rectangle follows the page's own aspect ratio, so a "
          "stale one stretches or crops the picture")
    check("photo-chain-from-rebind",
          "_ResizePhotoEffects()" in body(renderer, "ID3D11Texture2D* Renderer::_ResizeEffects("),
          "the photo chain must be reached through the normal rebinding path")
    copy_body = body(renderer, "void Renderer::_CopySceneToTarget(")
    check("photo-scene-scaled-to-dest",
          "CalcPhotoSceneViewport" in copy_body and "_DrawPhotoSceneScaled(scene, rtv, view," in copy_body
          and "Draw(3, 0)" in body(renderer, "void Renderer::_DrawPhotoSceneScaled("),
          "the photo chain always outputs a frame-sized (stretched) image and the "
          "presentation copies 1:1, so the photo session must draw the scene scaled into "
          "the fitted rectangle: otherwise the photo fills the whole screen with its "
          "aspect lost, whatever _destRect says")
    scaled_body = body(renderer, "void Renderer::_DrawPhotoSceneScaled(")
    check("photo-scene-copy-before-draw",
          "CopyResource(_photoSceneCopy.get(), scene)" in scaled_body
          and scaled_body.index("CopyResource(_photoSceneCopy.get(), scene)")
              < scaled_body.index("Draw(3, 0)")
          and "CreateShaderResourceView(scene" not in scaled_body,
          "a keyed-mutex shared texture allows nothing but copying out of itself: "
          "the SRV on it failed every frame and photos that need the scaled draw "
          "(everything not exactly screen-shaped) stayed black after the background "
          "clear; the scene must first be copied into a private texture and only "
          "then drawn from it")
    passthrough_body = body(renderer, "bool Renderer::SetPassThroughActive(")
    eye_guard = text("GMagpie.Core/OverlayDrawer.cpp")
    eye_at = eye_guard.index("Overlay_Toolbar_PassThrough")
    scene_body = body(renderer, "ID3D11Texture2D* Renderer::_PassThroughScene(")
    check("compare-off-in-photo-session",
          0 <= passthrough_body.find("_frontendPhotoOriginalValid")
              < passthrough_body.find("_passThroughRequested = true;")
          and 0 <= scene_body.find("if (ScalingWindow::Get().Options().photoSession)")
              < scene_body.find("_passThroughFrames.FrontendTexture")
          and "Options().photoSession" not in eye_guard[max(0, eye_at - 1500):eye_at],
          "Compare in a photo session must show the page's original (the preview frame), never "
          "the capture reference frame: the photo source sleeps between pages, and the capture "
          "pass-through hung the next photo on the reference slot. The eye button stays offered")

    # --- PhotoFrameSource: the first page is presented like every other page --
    photos = text("GMagpie.Core/PhotoFrameSource.cpp")
    initialize = body(photos, "bool PhotoFrameSource::_Initialize() noexcept")
    update = body(photos, "FrameSourceState PhotoFrameSource::_Update() noexcept")
    check("first-page-presented",
          "_firstFramePending = true" in initialize
          and "if (_firstFramePending)" in update
          and "_MarkNewPresentation();" in update
          and "++_captureSequence" not in initialize,
          "the first photo is decoded before the renderer exists, so its frame must be "
          "presented through the same tail as every page (_MarkNewPresentation): without "
          "it the chain and the destination rectangle are never computed for page one and "
          "the first page stays black until the user pages forward")

    # Прозрачные PNG/WebP: альфа запрошена straight, прозрачное скомпоновано над чёрным.
    # Ignore не обязуется сохранять альфу, а принудительная альфа без композита
    # оставляла RGB прозрачных пикселей (белый фон PNG) на экране.
    decode = body(photos, "bool PhotoFrameSource::DecodeCanvas(")
    webp = body(photos, "uint32_t PhotoFrameSource::_ComposeGifFrame(")
    webp = webp[webp.index("if (!player.webpDelays.empty())"):]
    webp = webp[:webp.index("const auto fillRect")]
    check("png-alpha-over-black",
          "wgi::BitmapAlphaMode::Straight," in decode
          and "NormalizeDecodedPhotoBgra(" in decode
          and "wgi::BitmapAlphaMode::Straight," in webp
          and "CompositeBgraOverBlack(" in webp
          and "dst[x] = 0xFF" not in photos,
          "a transparent PNG kept its RGB as an opaque background: the decoder alpha "
          "must be requested as Straight, and transparent pixels must be composited "
          "over black before the alpha is forced to 255 (the chain treats the frame "
          "as opaque straight BGRA)")
    # Ожидание апскейла перед автопереходом: страница тегирована номером, Tick
    # не переключает, пока апскейл страницы не готов; таймаутного коммита нет.
    gallery_source = text("GMagpie/GalleryService.cpp")
    timer_body = body(gallery_source, "bool GalleryService::_EnsureAutoTimer(")
    wait_body = body(gallery_source, "bool GalleryService::_WaitForUpscale(")
    check("slideshow-waits-for-upscale",
          timer_body.count("gallery_status::IsUpscaleReady(") >= 2
          and timer_body.count("_WaitForUpscale(") >= 2
          and timer_body.index("_CommitPendingPage()") > timer_body.index("_WaitForUpscale(")
          and "UPSCALE_POLL" in wait_body and "return true" in wait_body,
          "the auto-advance must wait for the current page upscale and then for the "
          "prepared next page upscale before committing it, without a timeout commit: "
          "a timeout commit showed the red pending counter the user keeps seeing")
    renderer_notify = body(renderer, "static void NotifyPhotoUpscaleState(")
    check("upscale-state-tagged-with-page",
          "static_cast<LPARAM>(page)" in renderer_notify,
          "the upscale state must carry the page it belongs to: without the tag a late "
          "message of the previous page counts as readiness of the new one")
    settings_ns = gallery_source[gallery_source.index("namespace gallery_settings {"):]
    check("settings-dialog-dark",
          "COLOR_BTNFACE" not in settings_ns
          and "BS_OWNERDRAW" in settings_ns
          and "case WM_DRAWITEM:" in settings_ns
          and "DwmSetWindowAttribute" in settings_ns,
          "the slideshow settings window is a Win32 window over the photo: it must paint "
          "its own dark palette (background, text, edits, owner-drawn buttons and checks, "
          "dark title bar), not the system light colours")

    # Окно масштабирования ищем только в своём процессе: у соседнего Magpie своё.
    start_impl = body(text("GMagpie.Core/ScalingWindow.cpp"), "ScalingError ScalingWindow::_StartImpl(")
    popup_check = body(text("GMagpie/ScalingService.cpp"), "static bool IsPopupWindow(")
    check("scaling-window-own-process",
          "Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME)" in start_impl
          and "FindWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME" not in start_impl
          and "Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME)" in popup_check
          and "FindWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME" not in popup_check,
          "a scaling window of another process (ordinary Magpie) must not block our gallery: "
          "both the session start and the popup test must look only at their own process")

    # Фото: поля letterbox - часть кадра и место счётчика, курсор туда не запираем
    cursor_source = text("GMagpie.Core/CursorManager.cpp")
    check("cursor-free-in-photo-letterbox",
          cursor_source.count("!options.photoSession;") == 1
          and cursor_source.count("!ScalingWindow::Get().Options().photoSession;") >= 2,
          "the gallery must not confine the cursor to the photo rect: the letterbox is part "
          "of the frame and holds the counter, so all three letterbox decisions (update, "
          "monitor clip, stop-capture remap) are disabled for photo sessions")

    # Фото: обычный системный курсор вместо нарисованного (тот виден только в изображении)
    check("photo-uses-system-cursor",
          "options.photoSession);" in cursor_source
          and renderer.count("!ScalingWindow::Get().Options().photoSession;") >= 3
          and "!window.Options().photoSession;" in renderer
          and "!scaling.Options().photoSession" in renderer,
          "the photo show must use the ordinary system cursor and not draw its own: the drawn "
          "cursor is only visible over the image, so the counter in the letterbox is "
          "unreachable")

    # Счётчик доступен всегда: настройку «правка по наведению» убрали, клик не гейтится
    hook_body = body(gallery_source, "LRESULT CALLBACK GalleryService::_MouseHookProc(")
    check("counter-always-enabled",
          "GalleryCounterEdit" not in text("GMagpie/AppSettings.h")
          and "_counterEditEnabled" not in gallery_source
          and "IDC_COUNTER_CHECK" not in gallery_source
          and "Gallery_Settings_CounterEdit" not in gallery_source
          and "_UpdateCounterHover(" in hook_body
          and "WM_MOUSEMOVE &&" not in hook_body
          and "WM_LBUTTONUP) &&" not in hook_body,
          "the photo counter must be editable unconditionally: hovering highlights it and "
          "a click opens the page input; the setting gating it was removed, so the click "
          "must not silently pass through")

    # Копирование в буфер из меню галереи: апскейльнутая (состояния явные) и оригинал
    copy_body = body(renderer, "winrt::fire_and_forget Renderer::CopyPhotoUpscaledToClipboard(")
    check("copy-upscaled-to-clipboard",
          'ID_COPY_UPSCALED, _ResourceString(L"Gallery_Menu_CopyUpscaled")' in gallery_source
          and 'ID_COPY_ORIGINAL, _ResourceString(L"Gallery_Menu_CopyOriginal")' in gallery_source
          and "_CopyCurrentUpscaled" in gallery_source
          and "_CopyCurrentOriginal" in gallery_source
          and "PHOTO_UPSCALE_PENDING" in copy_body
          and "PHOTO_UPSCALE_APPLIED" in copy_body
          and "copyToClipboardOnly" in renderer
          and 'RegisterClipboardFormatW(L"JPEG")' in text("GMagpie.Core/ClipboardHelper.cpp"),
          "the gallery menu must copy the currently selected upscaler variant (or the "
          "original) to the clipboard next to Save As: a pending upscale must toast "
          "not-ready instead of silently copying the original, and the clipboard "
          "offers DIB+PNG+JPEG - JPEG beside PNG, never instead of it")

    # Локальный HTTP API апскейла: только loopback, только по галочке, скрытая сессия
    api_server = text("GMagpie/GalleryApiServer.cpp")
    check("local-upscale-api",
          'inet_pton(AF_INET, "127.0.0.1"' in api_server
          and "/upscale" in api_server
          and "bool _galleryApiServer = false;" in text("GMagpie/AppSettings.h")
          and "ClientDisconnected" in api_server
          and "client disconnected" in api_server
          and "_FailApiRequest(_apiCurrent" not in gallery_source
          and "keepAlive" in body(gallery_source, "void GalleryService::_FailApiRequest(")
          and "_CompleteApiRequest(keepAlive" in body(gallery_source, "void GalleryService::_FailApiRequest(")
          and "if (_clipboardSession || _apiSession) return;" in body(gallery_source, "void GalleryService::_PersistSession(")
          and "PhotoApiReadiness" in renderer
          and "bool quiet = false" in text("GMagpie.Core/Renderer.h"),
          "the local upscale API must listen on loopback only and only behind its "
          "setting, run a hidden session that never shows the slideshow or toasts, "
          "and never persist the session (Continue must not be overwritten)")

    # Галочка API живёт в главных настройках, а не в диалоге галереи
    check("api-toggle-in-main-settings",
          "Home_Advanced_ApiServer" in text("GMagpie/SettingsPage.xaml")
          and "IsGalleryApiServer" in text("GMagpie/SettingsViewModel.cpp")
          and "SetApiServerEnabled" in text("GMagpie/GalleryService.cpp")
          and "IDC_API_CHECK" not in gallery_source
          and "Gallery_Settings_ApiServer" not in text("GMagpie/Resources.language-ru.resw"),
          "the API toggle belongs in the main Settings page (Advanced group), not in "
          "the gallery dialog: the ViewModel drives SetApiServerEnabled and the "
          "dialog must not carry its own API checkbox or string")

    # Порт API задаётся в тех же главных настройках, а не правкой конфига
    check("api-port-in-ui",
          "Home_Advanced_ApiServerPort" in text("GMagpie/SettingsPage.xaml")
          and "GalleryApiPort" in text("GMagpie/SettingsViewModel.idl")
          and "GalleryApiPort" in text("GMagpie/SettingsViewModel.cpp")
          and "SetApiServerPort" in text("GMagpie/GalleryService.cpp")
          and "_galleryApiPort > 65535" in text("GMagpie/AppSettings.cpp")
          and "cancelled" in body(gallery_source, "bool GalleryService::BeginApiUpscale(")
          and "cancelled" in api_server,
          "the API port must be settable in the main Settings UI next to its toggle "
          "(persisted to galleryApiPort, server restarted on change with rollback), "
          "and a request cancelled before BeginApiUpscale runs must not start a session")

    # Именованный апскейлер, совпадающий с первым эффектом профиля, обязан маппиться в -1:
    # _EnsureUpscalerSnapshot вырезает его из цикла, поиск только по циклу даёт ложный 503
    check("api-vsr-profile-original",
          "_originalFirst[0].name == id" in body(gallery_source, "int GalleryService::_MapApiUpscaler("),
          "a named API upscaler equal to the profile's first effect (erased from the "
          "cycle into position -1) must map to -1 (profile original), not to -3 unavailable")

    # Ctrl+V с картинкой из буфера: XAML-обработчик главного окна, сессия не сохраняется
    rootpage = text("GMagpie/RootPage.cpp")
    check("clipboard-image-opens-unsaved",
          "RootPage_PreviewKeyDown" in text("GMagpie/RootPage.xaml")
          and "RootPage_PreviewKeyDown" in rootpage
          and "GetFocusedElement(XamlRoot())" in rootpage
          and "try_as<TextBox>()" in rootpage
          and "StartClipboardImage" in gallery_source
          and "if (_clipboardSession || _apiSession) return;" in body(gallery_source, "void GalleryService::_PersistSession(")
          and "ClipboardHasImage" in text("GMagpie.Core/include/ClipboardImage.h")
          and "SaveClipboardImageToFile" in text("GMagpie.Core/include/ClipboardImage.h")
          and "_clipboardPendingDelete" in gallery_source,
          "Ctrl+V in the focused main window with an image on the clipboard must open it "
          "in the upscaler without saving the session (the Continue button keeps the "
          "previous album): the key is owned in XAML PreviewKeyDown, never in a "
          "low-level hook, and a clipboard session suppresses _PersistSession")

    # Клик решает z-порядок, а показ активируется сам при старте
    click_body = body(gallery_source, "bool GalleryService::_IsClickOnPhoto(")
    check("click-follows-z-order",
          "IsAboveInZOrder(root, output)" in click_body
          and "WS_EX_TOPMOST" not in click_body,
          "a click on a window above the show (another app, or GMagpie's own main window) "
          "must go to that window: the old WS_EX_TOPMOST heuristic stole clicks from any "
          "non-topmost program lying above the gallery")
    check("photo-foreground-on-start",
          "_OnScalingStarted();" in body(gallery_source, "bool GalleryService::_StartShowFromPlaylist(")
          and "AttachThreadInput"
              in body(gallery_source, "void GalleryService::_BringPhotoToForeground("),
          "opening the show must bring the photo window to the front (above the active "
          "window, including GMagpie's main window), without stealing focus from a program "
          "the user switched to during the ~2 s start")

    # Меню перехода между соседними папками: подменю из ListSiblingFolders,
    # отдельный диапазон id и переключение без перезапуска сессии.
    menu_body = body(gallery_source, "void GalleryService::_ShowContextMenu(")
    switch_body = body(gallery_source, "void GalleryService::_SwitchAlbumTo(")
    check("sibling-folders-menu",
          "ListSiblingFolders(_folder" in menu_body
          and "ID_FOLDER_BASE" in menu_body
          and "command >= ID_FOLDER_BASE && command < ID_FOLDER_END" in menu_body
          and "_SwitchAlbumTo(siblingFolders[folderIndex])" in menu_body
          and "_CancelPendingAuto(false);" in switch_body
          and not re.search(r'(?<![_.])\b(Stop|Start)\(', switch_body),
          "the jump menu lists the parent's subfolders (current marked), its ids live in "
          "their own range, the choice switches the album in place: a session Stop/Start "
          "there races the async teardown")
    paused_body = body(gallery_source, "void GalleryService::_SetPaused(bool paused)")
    check("pause-has-no-toast",
          "ToastService" not in paused_body,
          "Space must not pop a toast over the photo (the user found it in the way): "
          "pausing the slideshow needs no overlay")
    status_body = body(gallery_source, "void GalleryService::_UpdateStatusOverlay(")
    check("hover-highlight-survives-status-update",
          "if (_hoverHighlighted) {\n\t\tgallery_status::SetHighlight(true);" in status_body,
          "the status line is refreshed on every page and Update clears the hover highlight: "
          "a shown highlight must be restored, otherwise it flickers off and the one-shot "
          "hover timer never re-arms until the cursor leaves and returns")

    # Диагностика кучи: выключена по умолчанию, проверки на своём потоке, обработчик
    # не глотает исключение и не ловит first-chance AV (только порчу кучи в VEH).
    check("heap-diagnostics-wired",
          "HeapValidate(GetProcessHeap(), 0, nullptr)"
              in body(gallery_source, "void GalleryService::_HeapCheckThreadProc(")
          and "AddVectoredExceptionHandler"
              in body(gallery_source, "void GalleryService::_StartHeapChecks(")
          and "SetUnhandledExceptionFilter"
              in body(gallery_source, "void GalleryService::_StartHeapChecks(")
          and "request_stop" in body(gallery_source, "void GalleryService::_StopHeapChecks(")
          and "CreateFileW" in body(gallery_source, "void GalleryService::_WriteDiagnosticReport(")
          and "WriteFile(" in body(gallery_source, "void GalleryService::_WriteDiagnosticReport(")
          and "RtlCaptureStackBackTrace"
              in body(gallery_source, "void GalleryService::_WriteDiagnosticReport(")
          and "ExceptionCode != 0xC0000374"
              in body(gallery_source, "LONG CALLBACK GalleryService::_VectoredHandler("),
          "a heap corruption must leave a crash report with a stack and breadcrumbs "
          "without blocking the show: validation runs on its own thread, the VEH only "
          "takes heap corruption (first-chance AVs are normal), and the handler never "
          "swallows the exception")
    check("heap-checks-default-off",
          "bool _galleryHeapChecks = false;" in text("GMagpie/AppSettings.h"),
          "heap diagnostics slow the show down (HeapValidate holds the heap lock) and "
          "must stay opt-in, like every new feature")

    # Автопереход готовит следующую страницу под удержанием кадра и отменяется
    # с возвратом запроса на показанную страницу.
    copy_body_hold = body(renderer, "void Renderer::_CopySceneToTarget(")
    check("autoadvance-holds-original",
          copy_body_hold.count("_photoHoldOriginal.load(") >= 2
          and "_isPassThroughActive" in copy_body_hold,
          "the auto-advance must not show the next page's pre-upscale original: both "
          "photo branches honour the hold, but Compare (pass-through) must still show "
          "the original")
    check("autoadvance-cancel-restores-page",
          "_CancelPendingAuto(false);" in body(gallery_source, "void GalleryService::_Navigate(")
          and "_CancelPendingAuto(false);" in body(gallery_source, "void GalleryService::_Cleanup(")
          and "_CancelPendingAuto(true);" in body(gallery_source, "void GalleryService::_ShowContextMenu(")
          and "RequestPhoto(_playlist[_index])"
              in body(gallery_source, "void GalleryService::_CancelPendingAuto("),
          "a user action during the prepared page must drop the hold and steer the pipeline "
          "back to the shown page; navigation requests its own page, stopping has nothing "
          "to restore")

    # Бюджет видеопамяти: решение принимается до построения апскейла и до предзагрузки модели
    resize_body = body(renderer, "ID3D11Texture2D* Renderer::_ResizePhotoEffects(")
    budget_body = body(renderer, "size_t Renderer::_BudgetLimitedStages(")
    vsr_plan_body = body(renderer, "void Renderer::_UpdatePhotoVsrPlan(")
    check("vram-budget-guard",
          "DecidePhotoUpscale(" in budget_body
          and "AvailableVideoMemory()" in budget_body
          and "_BudgetLimitedStages(" in resize_body
          and "DecidePhotoUpscale(" in vsr_plan_body
          and vsr_plan_body.index("DecidePhotoUpscale(") < vsr_plan_body.index("RTXVideoDenoiser::Preload("),
          "a page whose upscale needs more video memory than is free must not be upscaled: "
          "the decision is taken before the chain is built (both the first page and page "
          "rebuilds) and before the prefetcher loads the VSR model")

    # --- ScalingService: a photo session must not relaunch the app -----------
    restart = [m for m in re.findall(r"shouldRestartForSmoothMotion\s*=\s*([^;]+);",
                                     text("GMagpie/ScalingService.cpp"))
               if "IsSmoothMotionCompatibilityMode" in m]
    check("no-restart-for-photos",
          len(restart) == 1 and "!_photoSessionActive" in restart[0],
          "the app must not relaunch itself after a slideshow: it raced manual launches "
          "('already one instance running' / 'scaling session in progress')")

    scaling = text("GMagpie/ScalingService.cpp")
    start_photo = body(scaling, "bool ScalingService::StartPhotoSession(")
    check("photo-session-build-mode-fallback",
          "EffectDisabledAtBuildTime(effect.name)" in start_photo
          and "profile.scalingMode = static_cast<int>(*fallback);" in start_photo,
          "a default profile pointing at a mode whose native effect is compiled out of the "
          "build killed the slideshow at renderer init (\"opens and instantly closes\"); the "
          "session must fall back to the first build-supported mode instead of starting a doomed one")

    # --- GalleryService: input belongs to the slideshow only when focused ----
    gallery = text("GMagpie/GalleryService.cpp")
    keyboard = body(gallery, "LRESULT CALLBACK GalleryService::_KeyboardHookProc(")
    check("keys-come-from-tested-map",
          "DecideGalleryKey(((KBDLLHOOKSTRUCT*)lParam)->vkCode)" in keyboard
          and "case VK_" not in keyboard,
          "the meaning of a key must come from the tested map, not from an inline switch in the hook")
    check("keys-need-focus", guarded_by(keyboard, "_OnKeyAction(action)", "_IsSessionForeground()"),
          "hotkeys including Esc must reach ordinary applications while the slideshow is "
          "not in the foreground")
    check("hook-defers-actions",
          "TryEnqueue([action] { GalleryService::Get()._OnKeyAction(action); })" in keyboard
          and "self._OnKeyAction(" not in keyboard
          and "TryEnqueue([delta] { GalleryService::Get()._OnMouseWheel(delta); })"
              in body(gallery, "LRESULT CALLBACK GalleryService::_MouseHookProc(")
          and "self._OnMouseWheel(" not in body(gallery, "LRESULT CALLBACK GalleryService::_MouseHookProc("),
          "the LL hooks only decide and swallow; the action (Delete runs SHFileOperationW with a modal "
          "pump, Stop, toasts, XAML progress) runs from the dispatcher queue, otherwise exceeding "
          "LowLevelHooksTimeout makes Windows silently remove the hook")
    check("menu-owns-input-while-open",
          "!self._menuOpen" in keyboard and "!self._menuOpen" in body(gallery, "LRESULT CALLBACK GalleryService::_MouseHookProc("),
          "while the context menu is open the arrows/Enter/Esc/wheel belong to it: without the "
          "pass-through the keys paged the album behind the menu")
    menu = body(gallery, "void GalleryService::_ShowContextMenu(")
    check("menu-is-native-and-modal-safe",
          "TrackPopupMenuEx" in menu and "TPM_RETURNCMD" in menu and "_menuOpen = true" in menu
          and "_menuOpen = false" in menu
          and "_ShowContextMenu(" in body(gallery, "LRESULT CALLBACK GalleryService::_MouseHookProc(")
          and "TryEnqueue([pt] { GalleryService::Get()._ShowContextMenu(pt, true); });"
              in body(gallery, "LRESULT CALLBACK GalleryService::_MouseHookProc("),
          "the menu is the system popup menu (mouse and keyboard for free); it is modal, so it may only "
          "be opened from the dispatcher queue, never from inside the LL hook (LowLevelHooksTimeout)")
    check("right-click-opens-menu",
          "(wParam == WM_RBUTTONDOWN || wParam == WM_RBUTTONUP)"
              in body(gallery, "LRESULT CALLBACK GalleryService::_MouseHookProc(")
          and "OpenMenu" in body(gallery, "void GalleryService::_OnKeyAction("),
          "the right mouse button and Num6 both open the same context menu")
    candidates = body(gallery, "static const std::vector<std::string> UPSCALER_CANDIDATES")
    check("acnet-in-upscaler-cycle", '"ACNet"' in candidates and '"Lanczos"' not in candidates,
          "ACNet is the only competitor to VSR and must stay in the menu; the plain resamplers "
          "(Lanczos, Jinc, NIS) were hidden at the user's request")
    check("vsr-in-upscaler-cycle",
          "#ifdef MP_ENABLE_RTX_VIDEO_DENOISE" in candidates
          and "NVIDIA_VFX_VSR_ID" in candidates
          and "info->CanScale()" in gallery,
          "the user asked for RTX VSR in the picker: the list must include it, but only in "
          "builds where the native RTX Video backend is compiled in (offering it in a build "
          "without the SDK killed the session on selection), gated again by the runtime "
          "availability check that skips machines without the VFX runtime")
    check("anime4k-in-upscaler-cycle",
          "std::string(ANIME4K_GAN_X3_ID)" in candidates
          and 'if (lower == L"anime") return findCycle(std::string(ANIME4K_GAN_X3_ID));'
              in body(gallery, "int GalleryService::_MapApiUpscaler("),
          "the user asked for Anime4K in the upscaler picker: GAN x3 L must be a cycle "
          "candidate and reachable by its API name anime; the effect id is one shared "
          "constant (PhotoBudget.h), so the menu and the API cannot drift apart")
    upscaler_whitelist = re.search(r"knownUpscalers\{([^}]*)\}", api_server)
    check("anime-in-api-whitelist",
          upscaler_whitelist is not None and '"anime"' in upscaler_whitelist.group(1),
          "the HTTP layer has its own whitelist of upscaler names: without anime there, "
          "the request is rejected with 400 before _MapApiUpscaler runs, so adding the "
          "alias to the mapper alone would leave the API broken")
    guard_body = body(renderer, "size_t Renderer::_BudgetLimitedStages(")
    guard_at = guard_body.find("FixedUpscaleExceedsChainLimit(")
    budget_at = guard_body.find("DecidePhotoUpscale(")
    check("anime4k-chain-limit-guard",
          guard_at >= 0 and budget_at >= 0 and guard_at < budget_at
          and "ANIME4K_GAN_X3_ID" in guard_body
          and "for (size_t i = 0; i < keep; ++i)" in guard_body[:guard_at]
          and "CalcOutputSize(" in guard_body[guard_at:],
          "Anime4K x3 writes its 3x ratio into UV: when the chain safeguard clamps the "
          "output the picture shifts and gets cropped. The guard must sit inside the walk "
          "over the kept stages (the effect need not be first in the profile chain) and "
          "bail out to the original before the VRAM decision")

    mouse = body(gallery, "LRESULT CALLBACK GalleryService::_MouseHookProc(")
    check("wheel-data-source",
          "HIWORD(((MSLLHOOKSTRUCT*)lParam)->mouseData)" in mouse
          and "wParam == WM_MOUSEWHEEL || wParam == WM_MOUSEHWHEEL" in mouse,
          "a low-level mouse hook carries the wheel delta in MSLLHOOKSTRUCT.mouseData; "
          "reading wParam made the delta always 0 and the wheel did nothing")
    check("wheel-need-focus", guarded_by(mouse, "_OnMouseWheel(delta)", "_IsSessionForeground()"),
          "the wheel must page only while the slideshow is in the foreground")

    cycle_body = body(gallery, "bool GalleryService::_ApplyUpscaler(int next, bool silent)")
    check("restart-keeps-page",
          "RestartPhotoEffects(std::move(effects)" in cycle_body
          and "RequestPhoto(_playlist[_index])" in cycle_body
          and cycle_body.index("RestartPhotoEffects(std::move(effects)")
              < cycle_body.index("RequestPhoto(_playlist[_index])"),
          "picking an upscaler rebuilds the session, which loads the album's first photo; "
          "the gallery must re-request the current page immediately after the restart")
    # --- мягкая смена апскейлера: перестройка цепи без пересоздания окна ---
    soft_restart = body(text("GMagpie.Core/ScalingWindow.cpp"),
                        "void ScalingWindow::_SoftRestartWithEffectParameters(")
    rebuild = body(renderer, "Renderer::PhotoChainRebuildResult Renderer::RebuildPhotoChain(")
    check("soft-restart-rebuilds-in-place",
          "RebuildPhotoChain(" in soft_restart
          and "Destroy()" not in soft_restart and "Start(" not in soft_restart
          and "_StartImpl" not in soft_restart and "DestroyWindow" not in soft_restart
          and "_ResizeEffects()" in rebuild
          and "SetPassThroughActive(false)" in rebuild
          and "DestroyWindow" not in rebuild and "_presenter" not in rebuild,
          "the upscaler switch must rebuild the effect chain on the live session: no window, "
          "presenter or swapchain teardown, and Compare resets exactly as before")
    soft_wait = body(renderer, "bool Renderer::_WaitForBackendTexturesSoft(")
    check("soft-restart-no-session-stop",
          "RequestStop" not in rebuild and "RequestStop" not in soft_wait
          and "_deferBackendRetirement" not in soft_wait,
          "a failed soft switch must leave the session alive: RequestStop is irreversible and "
          "_deferBackendRetirement blocks the retirement that an emergency full restart needs")
    publish = rebuild[rebuild.index("const auto publish = wil::scope_exit"):]
    publish = publish[:publish.index("if (IsStopping()) return;")]
    check("soft-restart-outcome-order",
          publish.index("_photoChainRebuildPending.store(false") < publish.index("_photoChainLateOutcome.store")
          and publish.index("_photoChainLateOutcome.store") < publish.index("SetEvent("),
          "the pending flag must be cleared before the outcome and the event: the frontend "
          "applies a queued request only once the flag is gone, and a late SetEvent is "
          "filtered by the outcome serial")
    resize_photo = body(renderer, "ID3D11Texture2D* Renderer::_ResizePhotoEffects(")
    full_rebuild_branch = resize_photo.find("if (_photoChainFullRebuild)")
    check("soft-restart-before-shortcut",
          full_rebuild_branch >= 0
          and full_rebuild_branch < resize_photo.find("CalcPhotoEffectStages(")
          and full_rebuild_branch < resize_photo.find("_photoChainSource.cx"),
          "the full-rebuild branch must run before the chain-reuse shortcut and before keep is "
          "computed from the OLD descriptions, or the switch silently keeps the old chain")
    full_rebuild = body(renderer, "ID3D11Texture2D* Renderer::_RebuildPhotoChainFull(")
    check("soft-restart-applied-and-plan",
          "Applied(_photoEffectOptionsAll)" in full_rebuild
          and full_rebuild.index("_UpdatePhotoVsrPlan()") > full_rebuild.index("_BuildEffects()"),
          "after a successful rebuild the applied snapshot must follow the FULL chain (a "
          "trimmed snapshot is merged back into options on the next source reposition and "
          "empties the session) and the VSR prefetch plan must be recomputed from the FRESH "
          "descriptions")
    check("soft-restart-flag-reset-before-trim",
          renderer.index("std::exchange(_photoChainFullRebuild, false)")
              < renderer.index("if (keep < _runtimeEffectOptions.size()) {"),
          "the full-rebuild flag must be cleared unconditionally before the trim branch: the "
          "recursive build must not re-enter the photo block and overwrite the full descriptions")
    check("cycle-dedup-profile-effect",
          "std::erase(_upscalerCycle, _originalFirst[0].name)" in
              body(gallery, "bool GalleryService::_EnsureUpscalerSnapshot()"),
          "when the profile mode's first effect is also a cycle entry (the shipped "
          "default profile is RTX VSR Ultra), the list showed the same upscaler twice "
          "and the cycle copy silently dropped the profile's parameters; the original "
          "row must stay the only instance and keep its parameters")
    delete_body = body(gallery, "void GalleryService::_DeleteCurrentPhoto(")
    check("delete-goes-to-recycle-bin",
          "FOF_ALLOWUNDO" in delete_body and "SHFileOperationW" in delete_body
          and "_DeleteCurrentPhoto();" in body(gallery, "void GalleryService::_OnKeyAction("),
          "Delete must never destroy the file (a wrong press has to stay recoverable "
          "from the Recycle Bin) and must be wired to the key map")
    check("delete-keeps-page-position",
          "PhotoIndexAfterDelete(_index" in delete_body and "_playlist.erase(" in delete_body,
          "after removing the file the show must continue with the photo that took its "
          "place (from the last page step back), via the tested pure function - not "
          "jump to page one")
    check("home-shows-gallery-progress",
          "ViewModel.GalleryProgressText" in text("GMagpie/HomePage.xaml")
          and "GalleryService::Get().ProgressIndex()" in text("GMagpie/HomeViewModel.cpp")
          and "ProgressChanged.Invoke(_index + 1" in body(gallery, "void GalleryService::_PresentCurrentPage(")
          and "ProgressChanged.Invoke(0, 0);" in body(gallery, "void GalleryService::_Cleanup("),
          "the home page shows the slideshow position next to the resume button (same "
          "'N / M' as the status line): the gallery must publish every page and the "
          "clear-on-stop, the view model must read the live position")
    app = text("GMagpie/App.cpp")
    check("gallery-lite-coexists",
          'L"-Gallery"' in body(app, "bool App::_CheckSingleInstance(")
          and "_galleryLiteMode = HasGalleryArgument(" in app
          and "if (!_galleryLiteMode) {\n\t\tShortcutService::Get().Initialize();" in app
          and "if (!_galleryLiteMode) {\n\t\tUpdateService::Get().Initialize();" in app,
          "the slideshow instance must live next to the user's GMagpie: its own "
          "single-instance group (no SHOWME/QUIT fights), no global hotkey hook, no "
          "update check - a plain launch keeps the original full behaviour")
    constants = text("Shared/CommonSharedConstants.h")
    check("gmagpie-instance-separated",
          "{d25d7cdb-b813-432d-87a4-26acfc07c899}" in constants
          and "{042e39d1-9f11-4304-8634-112ae210862e}" in constants
          and "{ee3e3646-3834-4faa-929c-1e50406cf8b8}" in app
          and "4C416227" not in constants and "BD7A3F98" not in constants
          and "E494C456" not in app
          and 'L"WM_GMAGPIE_SHOWME"' in constants and 'L"WM_GMAGPIE_QUIT"' in constants
          and 'L"GMagpieScalingChanged"' in constants and 'L"GMagpieTouchHelper"' in constants
          and 'L"WM_MAGPIE_SHOWME"' not in constants and 'L"MagpieScalingChanged"' not in constants
          and "Window_GMagpie_967EB565" in constants and "Window_Magpie_967EB565" not in constants
          and 'L"GMagpie_TouchHelper"' in constants and 'L"Magpie_TouchHelper"' not in constants
          and 'Text="GMagpie"' in text("GMagpie/TitleBarControl.xaml")
          and 'Content="GMagpie"' in text("GMagpie/SettingsPage.xaml"),
          "GMagpie and upstream Magpie must run side by side: every system-wide name "
          "(single-instance and elevated mutexes, the TouchHelper mutex, the registered "
          "SHOWME/QUIT/scaling messages and the two window classes found across "
          "processes) must be a GMagpie name, and the window title must say GMagpie")
    scaling = text("GMagpie/ScalingService.cpp")
    check("gallery-lite-no-foreground-watcher",
          "IsGalleryLiteMode()" in scaling
          and scaling.index("IsGalleryLiteMode()")
              < scaling.index("_checkForegroundTimer = dispatcher.CreateTimer()")
          and "if (_checkForegroundTimer)" in scaling,
          "two GMagpie instances must not both chase the foreground window - the lite "
          "gallery instance skips the watcher timer (and its immediate first tick), "
          "and Uninitialize must tolerate the timer never having been created")
    check("start-last-resets-failure-reason",
          "_lastStartFailure = GalleryStartFailure::Other;"
              in body(gallery, "bool GalleryService::StartLast(")[:400],
          "a resume that fails before Start (the folder vanished) must not leave the "
          "previous run's failure reason in place - the home toast would tell about "
          "the wrong problem")
    renderer_cpp = text("GMagpie.Core/Renderer.cpp")
    check("frontend-dest-rect-snapshot",
          "_frontendDestRect = _destRect;\n\t\t_frontendMotionAvailability" in renderer_cpp
          and "CalcPhotoSceneViewport(original ? _frontendPhotoOriginalDestRect : _frontendDestRect," in renderer_cpp
          and "CopySubresourceRegion(target, 0,\n\t\t\tdrawOffset.x + _frontendDestRect.left" in renderer_cpp,
          "the backend rewrites _destRect for the NEW photo before the frontend adopts its "
          "frame; a redraw of the old base frame with the live rectangle painted the old "
          "photo in the new bars (aspect flash) - the frontend must draw by the snapshot "
          "taken together with the frame")
    check("ngx-fault-keeps-frame-source",
          "while (GetMessage(&msg, NULL, 0, 0) > 0) {" in
              renderer_cpp[renderer_cpp.index("NgxRuntimeGuard::IsFaulted() &&"):][:1800],
          "a backend that returned on an NGX fault ran cleanupBackend (_frameSource.reset()) "
          "in parallel with the frontend photo lambdas - wait for WM_QUIT/join instead")
    check("restart-latest-request-wins",
          "serial != _restartSerial.load" in text("GMagpie.Core/ScalingRuntime.cpp"),
          "the first queued restart recreates the window and bumps RunId, so every later "
          "queued one died on the guards - only the newest request may run")
    check("stale-idle-tears-down-photo-session",
          "if (value == ScalingState::Idle && _photoSessionActive) {\n\t\t\t\t_photoStage.reset();" in scaling,
          "an Idle that no longer matches State() (photo session replaced by a forced "
          "game scaling) must still drop the photo flag/stage and notify the gallery")
    check("click-on-own-output-is-photo",
          all(token in body(gallery, "bool GalleryService::_IsClickOnPhoto(")
              for token in ("root == output", "root == stage", "root == status")),
          "the output window is sometimes not click-through (CursorManager toggles "
          "WS_EX_TRANSPARENT dynamically): the show's own windows must still count as the photo, "
          "while a window above the show (another app or GMagpie's main window) gets the click")
    check("gallery-start-timer-failure-cleans-up",
          "catch (const winrt::hresult_error& e)" in body(gallery, "bool GalleryService::_EnsureAutoTimer(")
          and "_Cleanup();" in body(gallery, "bool GalleryService::_StartShowFromPlaylist(")
          and "try {\n\t\tProgressChanged.Invoke(0, 0);" in gallery,
          "a throwing timer or progress subscriber must not leave hooks/session hanging "
          "or terminate the noexcept cleanup")
    show_body = body(gallery, "void GalleryService::_ShowCurrent(")
    present_body = body(gallery, "void GalleryService::_PresentCurrentPage(")
    check("page-request-first-in-hook",
          show_body.index("RequestPhoto(") < show_body.index("_PresentCurrentPage(")
          and "_UpdateStatusOverlay(" not in show_body
          and "_UpdateStatusOverlay();\n\t_PersistSession" not in present_body
          and "_statusUpdateQueued" in present_body,
          "_ShowCurrent runs inside the LL keyboard hook: the page request must go first and the "
          "status line (WIC file read) must be deferred to _PresentCurrentPage, or a loaded system "
          "stalls the hook and the next key press")
    check("upscale-state-notified-on-both-paths",
          re.search(r"_frontendFrameMetadata = directMetadata;\s*(?://[^\n]*\n\s*)*_NotifyPhotoUpscaleStateShown\(\);",
                    renderer_cpp) is not None,
          "the direct frontend path bypasses _UpdateFrontendBase: the upscale-state "
          "notification must also run there, or the status percentage stays red "
          "('upscale pending') forever even though the upscale frame is on screen")
    check("direct-path-keeps-geometry",
          "if (useDirectContent || directPinnedStable) {\n\t\t// Прямой путь не проходит через _UpdateFrontendBase"
          in renderer_cpp,
          "the direct frontend path bypasses _UpdateFrontendBase, the only other writer of "
          "_frontendDestRect: without the copy the photo is drawn 1:1 over the whole target "
          "(stretched) and the overlay is placed by an empty rectangle")
    check("stale-photo-skipped-with-limit",
          "\t\t\t\tif (_frameSource->HasPendingPhotoRequest()) {\n\t\t\t\t\tLogger::Get().Info(\"Фото: апскейл пропущен" in renderer_cpp
          and "std::chrono::steady_clock::now() < settleEnd" in renderer_cpp
          and "std::chrono::steady_clock::now() - waitStart < std::chrono::seconds(1)" in renderer_cpp,
          "a page the user already moved past must not cost GPU time (chain rebuild, upscale); "
          "its original is shown by the frontend anyway, so a held arrow still shows every page")
    cycle_loop = body(gallery, "bool GalleryService::_StartShowFromPlaylist(")
    cycle_loop = cycle_loop[cycle_loop.find("for (const std::string& name : UPSCALER_CANDIDATES)"):][:600]
    check("fixed-ratio-upscalers-listed",
          "GetEffect(" in cycle_loop and "CanScale()" not in cycle_loop
          and "if (_upscalerCycle.empty()) return false;" not in gallery,
          "ACNet has a fixed 2x output, so CanScale is false for it - filtering the menu list by "
          "CanScale dropped it silently, and an empty list hid even the current upscaler")
    check("chain-reuse-needs-same-texture",
          "&& _frameSource->PipelineTextureSerial() == _photoChainTextureSerial) {" in renderer_cpp,
          "the same size is not the same source texture: 1920 -> 2560 (skipped) -> 1920 recreates it, "
          "and a chain reused by size alone drew from the freed first texture (AV in d3d11 inside "
          "EffectDrawer::Draw)")
    check("no-forced-redraw-with-stale-chain",
          "\t\t\tif (_photoRebindPending) {\n\t\t\t\tLogger::Get().Info(\"Фото: принудительная перерисовка пропущена" in renderer_cpp,
          "a skipped page swaps the source texture (its descriptors are released) while the chain rebuild "
          "is deferred - a forced redraw with the old chain read freed descriptors and crashed the "
          "driver (AV in nvwgf2umx right after a skipped page of a different size)")
    request_body = body(renderer, "void Renderer::RequestPhotoFile(")
    copy_body = body(renderer, "void Renderer::_CopySceneToTarget(")
    check("photo-original-independent-of-upscale",
          0 <= request_body.find("_RequestPhotoOriginal(") < request_body.find("_frameSource->RequestPhotoFile(")
          and "const bool original = _IsPhotoOriginalShown() && !holdOriginal;" in copy_body
          and "_PublishPhotoPreview" not in renderer_cpp,
          "the page's original is decoded by its own thread and drawn by the frontend - never "
          "queued behind the backend: a running upscale (seconds for VSR) kept the previous photo "
          "on screen while the status percent was already red. A backend frame is shown only for "
          "the page it belongs to")
    frontend_body = body(renderer, "bool Renderer::_FrontendRender(")
    take_body = body(renderer, "void Renderer::_TakePhotoOriginal(")
    submit_body = body(renderer, "bool Renderer::_SubmitFrontendFrame(")
    check("first-frame-original-without-base",
          "photoOriginalOnly" in frontend_body
          and "if (photoOriginalOnly && !_frontendBaseValid) {" in frontend_body
          and "_frontendBaseNeedsPresent = true;" in take_body
          and "!_frontendBaseValid" in take_body
          and "if (_frontendBaseValid) {\n\t\t_frontendBaseNeedsPresent = true;" not in take_body
          and "_frontendBaseValid && _frontendPresentedBaseTexture" in submit_body
          and "if (!scene) {" in copy_body
          and "_DrawPhotoSceneScaled(nullptr, rtv, view," in copy_body
          and "CalcPhotoSceneViewport(_frontendPhotoOriginalDestRect, rendererRect," in copy_body,
          "at session start/restart there is no backend frame (base) yet while the chain rebuild "
          "loads the VSR model (~2 s), and the decoded original was gated behind that base - the "
          "user watched black for the whole rebuild (measured: original ready in 9 ms, first "
          "present 2007 ms later). The frontend must draw the original without the base, and the "
          "stable-copy bookkeeping must not copy a base that isn't there; _CopySceneToTarget must "
          "survive a null base too (it dereferenced it and crashed with 0xc0000005 right after "
          "the VSR model loaded)")
    delete_body = body(gallery, "void GalleryService::_DeleteCurrentPhoto(")
    check("status-percent-respects-exif",
          "System.Photo.Orientation" in body(gallery, "bool TryGetImageSize(")
          and "PhotoAppliesExifRotation(orientation)" in body(gallery, "bool TryGetImageSize("),
          "the frame is presented EXIF-rotated (the source decodes with "
          "RespectExifOrientation) while WIC GetSize reports the unrotated encoded "
          "size - the status percent must swap sides for orientations 5..8 or it "
          "inverts on phone portraits")
    check("delete-survives-message-pump",
          "_deleting" in delete_body and "scope_exit" in delete_body
          and "std::find(_playlist.begin(), _playlist.end(), path)" in delete_body
          and "if (!_running)" in delete_body,
          "SHFileOperationW pumps messages on the UI thread while the gallery's "
          "LL hooks and the auto timer are alive: without the re-entry guard and "
          "erasing by identity (not by a possibly moved index), a held Delete key "
          "erased the wrong entry or ran erase past end() (UB)")
    toastpage = text("GMagpie/ToastPage.cpp")
    check("gallery-toast-not-over-photo-center",
          gallery.count("scalingWindow, std::chrono::seconds(2), true);") >= 3
          and "if (bottomRight && tipSize.cx > 0 && tipSize.cy > 0) {" in toastpage
          and "frameRect.right - margin - tipSize.cx / 2" in toastpage
          and "\t\t\t\tif (_bottomRightAnchor) {\n\t\t\t\t\tif (const SIZE tipSize = _MeasureTip();" in toastpage,
          "gallery toasts (delete/favorite, pause, upscaler) used the center anchor and laid "
          "a bubble right over the photo (\"the tooltip in the middle of the picture\"); the "
          "anchor must shift to the bottom-right corner with the measured tip size, and the "
          "re-anchor must happen in the first LayoutUpdated (before the popup is painted), "
          "or the tip flashes centered before jumping to the corner")
    # единственное GDI-окно показа - строка состояния; список апскейлеров теперь системное меню
    overlay_bodies = [body(gallery, "void Update(const std::wstring& text")]
    check("overlay-owned-reanchors-below-photo",
          all("GW_OWNER" not in update_body and "0, 0, 0, 0, owner" not in update_body
              and "0, 0, 0, 0, nullptr" in update_body for update_body in overlay_bodies),
          "owned overlays follow their owner: the scaling output re-asserts its z-order "
          "on every page shown (WM_WINDOWPOSCHANGING forces HWND_TOPMOST) and the OS "
          "re-anchors owned windows right beneath it - the re-assert timer kept calling "
          "SetWindowPos(HWND_TOPMOST) while the window stayed one slot below the photo "
          "(measured: 'z-guard' fired every tick, probe and screenshot still saw the "
          "photo on top). The overlays must be ownerless topmost windows")
    check("overlay-insert-after-owner-sinks",
          all("SetWindowPos(g_hwnd.get(), HWND_TOPMOST, x" in update_body
              and "owner ? owner :" not in update_body for update_body in overlay_bodies),
          "SetWindowPos's hwndInsertAfter means insert AFTER (below) the given "
          "window: passing the owner handle placed the overlay exactly beneath the "
          "photo (the user saw 'the menu is right under the picture'); the overlays "
          "must sit at the top of the topmost band")
    gallery_text = text("GMagpie/GalleryService.cpp")
    check("overlay-reasserts-topmost",
          gallery_text.count("WM_TIMER:") == 1
          and gallery_text.count(
              "SetTimer(g_hwnd.get(), Z_REASSERT_TIMER, 200, nullptr)") == 1
          and "IsBelowOutputWindow" in gallery_text,
          "the scaling output re-asserts its z-order whenever a page is shown, so a "
          "one-shot placement loses (the probe screenshot showed the photo with "
          "neither the picker nor the counter): both overlay windows need the "
          "WM_TIMER guard that walks GW_HWNDPREV and returns the window to the top "
           "of the band")
    check("overlay-layered-sinks-below-photo",
          all("| WS_EX_LAYERED" not in update_body
              and "WS_EX_NOACTIVATE | WS_EX_TRANSPARENT," in update_body
              for update_body in overlay_bodies),
          "a live z-order probe (tests/probe_photo_gallery_zorder.ps1) showed that a "
          "WS_EX_LAYERED owned window still sinks below the owner when the owner "
          "presents through DComp, while the plain owned toast window stays on top: "
          "the overlays must be ordinary owned windows (opaque, like the toast)")
    check("resume-page-clamped",
          "PhotoResumeIndex(startIndex" in body(gallery, "bool GalleryService::Start(std::wstring folder"),
          "a saved page beyond the current album must clamp to an existing page")
    cleanup = body(gallery, "void GalleryService::_Cleanup() noexcept")
    check("state-saved-before-reset",
          "_PersistSession(true)" in cleanup and "_playlist.clear()" in cleanup
          and cleanup.index("_PersistSession(true)") < cleanup.index("_playlist.clear()"),
          "the resume state must be written before the session is torn down")
    check("prefetch-follows-direction",
          "PhotoPrefetchIndex(_index, _playlist.size(), _stepDirection)"
          in body(gallery, "void GalleryService::_PrefetchNext()"),
          "prefetching only forward left backward scrolling on a cold path (decode is most "
          "of the flip latency)")

    # --- Review follow-ups: the fixes that came out of the review ------------
    callback = body(gallery, "winrt::auto_revoke, [this](bool isScaling)")
    cleanup_enqueue = "TryEnqueue([this] {\n\t\t\t\tif (_running) {\n\t\t\t\t\t_Cleanup();"
    check("cleanup-not-from-its-own-event",
          cleanup_enqueue in callback
          and "_Cleanup()" not in callback[:callback.index(cleanup_enqueue)],
          "unsubscribing from inside the event's own callback removes the element while "
          "IsScalingChanged.Invoke walks the delegate list (Event.h forbids it) and could "
          "drop the next subscriber; the cleanup must go to the next dispatcher turn")
    check("photo-src-rect-single-writer",
          "_photoSrcRect = " not in body(renderer, "const RECT& Renderer::SrcRect() const noexcept")
          and "_photoSrcRect = " in body(renderer, "void Renderer::_UpdatePhotoSrcRect() noexcept")
          and "_UpdatePhotoSrcRect();" in body(renderer, "void Renderer::_UpdateDestRect() noexcept"),
          "SrcRect() returned a reference to a member it wrote, and it is called from the "
          "backend thread and from the window thread: a holder of `const RECT&` could see "
          "the value change under it. One writer (backend, next to _destRect) instead.")
    check("stage-released-on-stop",
          "_photoStage.reset()" in body(text("GMagpie/ScalingService.cpp"),
              "void ScalingService::_ScalingRuntime_StateChanged(ScalingState value)"),
          "the spec requires the invisible photo stage window to be released when the "
          "session stops; keeping it alive until the process exits leaks a top-level window")
    scaling = text("GMagpie/ScalingService.cpp")
    ensure_stage = body(scaling, "HWND ScalingService::_EnsurePhotoStage() noexcept")
    place_stage = body(scaling, "void ScalingService::_PlacePhotoStageAtCursor(HWND stage) noexcept")
    check("stage-on-cursor-monitor",
          ensure_stage.count("_PlacePhotoStageAtCursor(") == 2
          and all(token in place_stage for token in
                  ("GetCursorPos", "MonitorFromPoint", "PhotoStageRect(")),
          "the photo stage is the anchor the display is chosen from: every start must "
          "place it on the monitor under the mouse - on a reused window as well as a new one")

    # --- AppSettings: the resume state round-trips, and only when it exists --
    settings = text("GMagpie/AppSettings.cpp")
    save = body(settings, "std::string AppSettings::_Serialize(")
    check("resume-omitted-when-empty",
          "if (!data._galleryLastFolder.empty())" in save
          and save.index("if (!data._galleryLastFolder.empty())") < save.index('writer.Key("galleryLastFolder")'),
          "the config must not grow keys for a session nobody has started")
    check("resume-round-trip",
          'JsonHelper::ReadString(root, "galleryLastFolder"' in settings
          and 'JsonHelper::ReadUInt(root, "galleryLastIndex"' in settings,
          "the saved folder and page must be read back")

    # --- defaults: no autoplay unless someone asked for it -------------------
    cli = body(text("GMagpie/App.cpp"), "static void _TryStartGalleryFromCommandLine()")
    check("cli-default-interval",
          "double interval = 0.0;" in cli and "bool hasInterval = false;" in cli
          and "ParseGalleryInterval(argv[++i]).value_or(0.0)" in cli,
          "the interval default is 0 seconds; a negative or missing value must not start an "
          "autoplay nobody asked for, and an explicit --interval 0 must not be replaced by the saved value")
    check("ui-default-interval",
          "double _galleryInterval = 0.0;" in text("GMagpie/AppSettings.h")
          and "double _galleryInterval" not in text("GMagpie/HomeViewModel.h"),
          "the UI interval default must stay 0 as the user asked; AppSettings is its only source, "
          "the home page keeps no second copy")

    return failures


# Each entry recreates one defect that was actually fixed, in memory only.
OPEN_PHOTO_CHECK = "bool Renderer::_ShouldAppendBicubic(ID3D11Texture2D* outTexture) noexcept {\n\tconst ScalingOptions& options = ScalingWindow::Get().Options();\n\tconst bool sameMonitor = NeedsSameMonitorFill();\n\tif (options.photoSession) {"

REGRESSIONS = {
    "always-normalize": ("GMagpie.Core/Renderer.cpp",
        [("if (options.photoSession) {\n\t\t// ", "if (false) {\n\t\t// ")]),
    "always-normalize-first": ("GMagpie.Core/Renderer.cpp",
        [(OPEN_PHOTO_CHECK, OPEN_PHOTO_CHECK.replace(
            "\tif (options.photoSession) {",
            "\tif (options.photoSession) return false;\n\tif (options.photoSession) {"))]),
    "stage-count-is-predicted": ("GMagpie.Core/Renderer.cpp",
        [("CalcPhotoEffectStages(_photoEffectOptionsAll", "size_t(_photoEffectOptionsAll.size()) //")]),
    "empty-chain-guard": ("GMagpie.Core/Renderer.cpp",
        [("_effectDrawers.empty()\n\t\t\t\t? _frameSource->GetPipelineTexture()", "_effectDrawers.back()")]),
    "cleanup-not-from-its-own-event": ("GMagpie/GalleryService.cpp",
        [("App::Get().Dispatcher().TryEnqueue([this] {\n\t\t\t\tif (_running) {\n\t\t\t\t\t_Cleanup();\n\t\t\t\t}\n\t\t\t});",
          "_Cleanup();")]),
    "photo-src-rect-single-writer": ("GMagpie.Core/Renderer.cpp",
        [("\t_photoSrcRect = { 0, 0, static_cast<LONG>(desc.Width), static_cast<LONG>(desc.Height) };",
          "\tdesc.Width = desc.Height = 0;"),
         ("\t\treturn _photoSrcRect;", "\t\t_photoSrcRect = {};\n\t\treturn _photoSrcRect;")]),
    "stage-released-on-stop": ("GMagpie/ScalingService.cpp", [("\t\t\t\t_photoStage.reset();", "")]),
    "stage-on-cursor-monitor": ("GMagpie/ScalingService.cpp",
        [("\t\t_PlacePhotoStageAtCursor(_photoStage.get());", "")]),
    "no-restart-for-photos": ("GMagpie/ScalingService.cpp",
        [("!_photoSessionActive && AppSettings::Get().IsSmoothMotionCompatibilityMode()",
          "AppSettings::Get().IsSmoothMotionCompatibilityMode()")]),
    "keys-come-from-tested-map": ("GMagpie/GalleryService.cpp",
        [("const auto action = DecideGalleryKey(((KBDLLHOOKSTRUCT*)lParam)->vkCode);",
          "const auto vkCode = ((KBDLLHOOKSTRUCT*)lParam)->vkCode;\n"
          "\t\tconst auto action = vkCode == VK_LEFT || vkCode == VK_UP\n"
          "\t\t\t? GalleryKeyAction::PagePrev : GalleryKeyAction::PassThrough;")]),
    "keys-need-focus": ("GMagpie/GalleryService.cpp",
        [("if (action != GalleryKeyAction::PassThrough && self._IsSessionForeground()) {",
          "if (action != GalleryKeyAction::PassThrough) {")]),
    "menu-owns-input-while-open": ("GMagpie/GalleryService.cpp",
        [("if (nCode >= 0 && self._running && !self._apiSession && !self._menuOpen && !self._settingsOpen &&\n\t\t(wParam == WM_KEYDOWN",
          "if (nCode >= 0 && self._running &&\n\t\t(wParam == WM_KEYDOWN")]),
    "menu-is-native-and-modal-safe": ("GMagpie/GalleryService.cpp",
        [("App::Get().Dispatcher().TryEnqueue([pt] { GalleryService::Get()._ShowContextMenu(pt, true); });",
          "GalleryService::Get()._ShowContextMenu(pt, true);")]),
    "right-click-opens-menu": ("GMagpie/GalleryService.cpp",
        [("(wParam == WM_RBUTTONDOWN || wParam == WM_RBUTTONUP)", "(wParam == WM_RBUTTONDOWN)")]),
    "vsr-in-upscaler-cycle": ("GMagpie/GalleryService.cpp",
        [("\t, std::string(NVIDIA_VFX_VSR_ID)", "")]),
    "acnet-in-upscaler-cycle": ("GMagpie/GalleryService.cpp",
        [("\t\"ACNet\"\n", "\t\"Bicubic\"\n")]),
    "anime4k-in-upscaler-cycle": ("GMagpie/GalleryService.cpp",
        [("\t, std::string(ANIME4K_GAN_X3_ID)\n", "")]),
    "anime-in-api-whitelist": ("GMagpie/GalleryApiServer.cpp",
        [('"anime", ', "")]),
    "anime4k-chain-limit-guard": ("GMagpie.Core/Renderer.cpp",
        [("if (std::string_view(_photoEffectOptionsAll[i].name) == ANIME4K_GAN_X3_ID",
          "if (false")]),
    "cycle-dedup-profile-effect": ("GMagpie/GalleryService.cpp",
        [("\tstd::erase(_upscalerCycle, _originalFirst[0].name);\n", "")]),
    "delete-goes-to-recycle-bin": ("GMagpie/GalleryService.cpp",
        [("FOF_ALLOWUNDO | ", "")]),
    "delete-keeps-page-position": ("GMagpie/GalleryService.cpp",
        [("if (const auto next = PhotoIndexAfterDelete(_index, _playlist.size() + 1)) {",
          "if (const auto next = std::optional<size_t>(_index)) {")]),
    "compare-off-in-photo-session": ("GMagpie.Core/Renderer.cpp",
        [("\tif (ScalingWindow::Get().Options().photoSession) {\n\t\treturn _frontendPhotoOriginalValid",
          "\tif (false) {\n\t\treturn _frontendPhotoOriginalValid")]),
    "home-shows-gallery-progress": ("GMagpie/GalleryService.cpp",
        [("\tProgressChanged.Invoke(_index + 1, _playlist.size());\n", "")]),
    "gallery-lite-coexists": ("GMagpie/App.cpp",
        [(" std::wstring(CommonSharedConstants::SINGLE_INSTANCE_MUTEX_NAME) + L\"-Gallery\"",
          " CommonSharedConstants::SINGLE_INSTANCE_MUTEX_NAME")]),
    "gmagpie-instance-separated": ("Shared/CommonSharedConstants.h",
        [("{d25d7cdb-b813-432d-87a4-26acfc07c899}", "{4C416227-4A30-4A2F-8F23-8701544DD7D6}")]),
    "gallery-lite-no-foreground-watcher": ("GMagpie/ScalingService.cpp",
        [("if (!App::Get().IsGalleryLiteMode()) {", "if (true) {")]),
    "start-last-resets-failure-reason": ("GMagpie/GalleryService.cpp",
        [("\t// Причина отказа актуальна только для текущего запуска: иначе при недоступной\n"
          "\t// папке главной странице показался бы тост с причиной ПРОШЛОГО отказа\n"
          "\t_lastStartFailure = GalleryStartFailure::Other;\n", "")]),
    "status-percent-respects-exif": ("GMagpie/GalleryService.cpp",
        [("if (PhotoAppliesExifRotation(orientation)) {", "if (false) {")]),
    "delete-survives-message-pump": ("GMagpie/GalleryService.cpp",
        [("const auto it = std::find(_playlist.begin(), _playlist.end(), path);",
          "auto it = _playlist.begin() + (long long)_index;")]),
    "frontend-dest-rect-snapshot": ("GMagpie.Core/Renderer.cpp",
        [("CalcPhotoSceneViewport(original ? _frontendPhotoOriginalDestRect : _frontendDestRect,",
          "CalcPhotoSceneViewport(original ? _frontendPhotoOriginalDestRect : _destRect,")]),
    "ngx-fault-keeps-frame-source": ("GMagpie.Core/Renderer.cpp",
        [("\t\t\twhile (GetMessage(&msg, NULL, 0, 0) > 0) {\n\t\t\t\tDispatchMessage(&msg);\n\t\t\t}\n\t\t\treturn;\n\t\t}\n\t\tif (_sessionLifetime->IsStopping())",
          "\t\t\treturn;\n\t\t}\n\t\tif (_sessionLifetime->IsStopping())")]),
    "restart-latest-request-wins": ("GMagpie.Core/ScalingRuntime.cpp",
        [("serial != _restartSerial.load", "false && _restartSerial.load")]),
    "stale-idle-tears-down-photo-session": ("GMagpie/ScalingService.cpp",
        [("if (value == ScalingState::Idle && _photoSessionActive) {\n\t\t\t\t_photoStage.reset();",
          "if (false) {\n\t\t\t\t_photoStage.reset();")]),
    "gallery-start-timer-failure-cleans-up": ("GMagpie/GalleryService.cpp",
        [("} catch (const winrt::hresult_error& e) {", "} catch (...) {")]),
    "page-request-first-in-hook": ("GMagpie/GalleryService.cpp",
        [("\tScalingService::Get().RequestPhoto(_playlist[_index]);\n\t_PresentCurrentPage();",
          "\t_UpdateStatusOverlay();\n\tScalingService::Get().RequestPhoto(_playlist[_index]);\n\t_PresentCurrentPage();")]),
    "upscale-state-notified-on-both-paths": ("GMagpie.Core/Renderer.cpp",
        [("_frontendFrameMetadata = directMetadata;\n\t\t// Прямой путь",
          "_frontendFrameMetadata = directMetadata;\n\t\tif (false)\n\t\t// Прямой путь")]),
    "direct-path-keeps-geometry": ("GMagpie.Core/Renderer.cpp",
        [("\tif (useDirectContent || directPinnedStable) {\n\t\t// Прямой путь",
          "\tif (false) {\n\t\t// Прямой путь")]),
    "stale-photo-skipped-with-limit": ("GMagpie.Core/Renderer.cpp",
        [("\t\t\t\tif (_frameSource->HasPendingPhotoRequest()) {\n\t\t\t\t\tLogger::Get().Info(\"Фото: апскейл пропущен",
          "\t\t\t\tif (false) {\n\t\t\t\t\tLogger::Get().Info(\"Фото: апскейл пропущен")]),
    "click-on-own-output-is-photo": ("GMagpie/GalleryService.cpp",
        [("root == output || root == stage || root == status", "false")]),
    "fixed-ratio-upscalers-listed": ("GMagpie/GalleryService.cpp",
        [("if (EffectsService::Get().GetEffect(StrHelper::UTF8ToUTF16(effect))) {",
          "if (const auto info = EffectsService::Get().GetEffect(StrHelper::UTF8ToUTF16(effect)); info && info->CanScale()) {")]),
    "chain-reuse-needs-same-texture": ("GMagpie.Core/Renderer.cpp",
        [("\n\t\t&& _frameSource->PipelineTextureSerial() == _photoChainTextureSerial) {", ") {")]),
    "no-forced-redraw-with-stale-chain": ("GMagpie.Core/Renderer.cpp",
        [("\t\t\tif (_photoRebindPending) {\n\t\t\t\tLogger::Get().Info(\"Фото: принудительная перерисовка пропущена",
          "\t\t\tif (false) {\n\t\t\t\tLogger::Get().Info(\"Фото: принудительная перерисовка пропущена")]),
    "photo-original-independent-of-upscale": ("GMagpie.Core/Renderer.cpp",
        [("const bool original = _IsPhotoOriginalShown() && !holdOriginal;", "const bool original = false;")]),
    "gallery-toast-not-over-photo-center": ("GMagpie/ToastPage.cpp",
        [("if (bottomRight && tipSize.cx > 0 && tipSize.cy > 0) {", "if (false) {"),
         ("\t\t\t\tif (_bottomRightAnchor) {\n\t\t\t\t\tif (const SIZE tipSize = _MeasureTip();",
          "\t\t\t\tif (false) {\n\t\t\t\t\tif (const SIZE tipSize = _MeasureTip();")]),
    "first-frame-original-without-base": ("GMagpie.Core/Renderer.cpp",
        [("if (photoOriginalOnly && !_frontendBaseValid) {", "if (false) {"),
         ("if (!scene) {", "if (false) {"),
         ("\t\t\tif (view.left == 0 && view.top == 0 && view.right == 0 && view.bottom == 0) {\n\t\t\t\tview = { 0, 0, static_cast<LONG>(targetDesc.Width), static_cast<LONG>(targetDesc.Height) };", "")]),
    "photo-scene-scaled-to-dest": ("GMagpie.Core/Renderer.cpp",
        [("\t\t\t\t_DrawPhotoSceneScaled(scene, rtv, view, original ? _frontendPhotoOriginalSrv.get() : nullptr);", "")]),
    "photo-scene-copy-before-draw": ("GMagpie.Core/Renderer.cpp",
        [("\tdc->CopyResource(_photoSceneCopy.get(), scene);", "")]),
    "png-alpha-over-black": ("GMagpie.Core/PhotoFrameSource.cpp",
        [("wgi::BitmapAlphaMode::Straight,\n\t\t\ttransform",
          "wgi::BitmapAlphaMode::Ignore,\n\t\t\ttransform")]),
    "slideshow-waits-for-upscale": ("GMagpie/GalleryService.cpp",
        [("if (_WaitForUpscale(ready)) {", "if (false) {")]),
    "upscale-state-tagged-with-page": ("GMagpie.Core/Renderer.cpp",
        [("static_cast<LPARAM>(page)", "0")]),
    "settings-dialog-dark": ("GMagpie/GalleryService.cpp",
        [("wc.hbrBackground = BackgroundBrush();",
          "wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);")]),
    "pause-has-no-toast": ("GMagpie/GalleryService.cpp",
        [("void GalleryService::_SetPaused(bool paused) {\n\tif (paused) {",
          "void GalleryService::_SetPaused(bool paused) {\n\tToastService::Get();\n\tif (paused) {")]),
    "hover-highlight-survives-status-update": ("GMagpie/GalleryService.cpp",
        [("\tif (_hoverHighlighted) {\n\t\tgallery_status::SetHighlight(true);\n\t}\n", "")]),
    "heap-diagnostics-wired": ("GMagpie/GalleryService.cpp",
        [("HeapValidate(GetProcessHeap(), 0, nullptr)", "true")]),
    "heap-checks-default-off": ("GMagpie/AppSettings.h",
        [("bool _galleryHeapChecks = false;", "bool _galleryHeapChecks = true;")]),
    "autoadvance-holds-original": ("GMagpie.Core/Renderer.cpp",
        [("_photoHoldOriginal.load(std::memory_order_acquire) && !_isPassThroughActive",
          "false")]),
    "autoadvance-cancel-restores-page": ("GMagpie/GalleryService.cpp",
        [("_CancelPendingAuto(false);", "")]),
    "scaling-window-own-process": ("GMagpie.Core/ScalingWindow.cpp",
        [("Win32Helper::FindOwnWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME)",
          "FindWindow(CommonSharedConstants::SCALING_WINDOW_CLASS_NAME, nullptr)")]),
    "vram-budget-guard": ("GMagpie.Core/Renderer.cpp",
        [("DecidePhotoUpscale(", "PhotoUpscaleIgnored(")]),
    "cursor-free-in-photo-letterbox": ("GMagpie.Core/CursorManager.cpp",
        [("!options.photoSession;", ";")]),
    "photo-uses-system-cursor": ("GMagpie.Core/CursorManager.cpp",
        [("|| options.photoSession);", ");")]),
    "counter-always-enabled": ("GMagpie/GalleryService.cpp",
        [("} else if (wParam == WM_MOUSEMOVE) {", "} else if (wParam == WM_MOUSEMOVE && false) {")]),
    "clipboard-image-opens-unsaved": ("GMagpie/GalleryService.cpp",
        [("if (_clipboardSession || _apiSession) return;", "")]),
    "copy-upscaled-to-clipboard": ("GMagpie/GalleryService.cpp",
        [("AppendMenuW(menu.get(), MF_STRING, ID_COPY_UPSCALED, _ResourceString(L\"Gallery_Menu_CopyUpscaled\").c_str());", "")]),
    "local-upscale-api": ("GMagpie/GalleryApiServer.cpp",
        [("inet_pton(AF_INET, \"127.0.0.1\"", "inet_pton(AF_INET, \"0.0.0.0\"")]),
    "api-toggle-in-main-settings": ("GMagpie/SettingsPage.xaml",
        [("Home_Advanced_ApiServer", "")]),
    "api-port-in-ui": ("GMagpie/SettingsPage.xaml",
        [("Home_Advanced_ApiServerPort", "")]),
    "api-vsr-profile-original": ("GMagpie/GalleryService.cpp",
        [("_originalFirst[0].name == id", "false")]),
    "click-follows-z-order": ("GMagpie/GalleryService.cpp",
        [("IsAboveInZOrder(root, output)", "false")]),
    "photo-foreground-on-start": ("GMagpie/GalleryService.cpp",
        [("_OnScalingStarted();", "")]),
    "sibling-folders-menu": ("GMagpie/GalleryService.cpp",
        [("\t_CancelPendingAuto(false);\n", "")]),
    "overlay-owned-reanchors-below-photo": ("GMagpie/GalleryService.cpp",
        [("0, 0, 0, 0, nullptr, nullptr", "0, 0, 0, 0, owner, nullptr")]),
    "overlay-layered-sinks-below-photo": ("GMagpie/GalleryService.cpp",
        [("WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,",
          "WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED,")]),
    "overlay-insert-after-owner-sinks": ("GMagpie/GalleryService.cpp",
        [("SetWindowPos(g_hwnd.get(), HWND_TOPMOST, x, y, w, h",
          "SetWindowPos(g_hwnd.get(), owner ? owner : HWND_TOPMOST, x, y, w, h")]),
    "overlay-reasserts-topmost": ("GMagpie/GalleryService.cpp",
        [("SetTimer(g_hwnd.get(), Z_REASSERT_TIMER, 200, nullptr); // см. IsBelowOutputWindow\n",
          "")]),
    "photo-session-build-mode-fallback": ("GMagpie/ScalingService.cpp",
        [("\t\t\tprofile.scalingMode = static_cast<int>(*fallback);", "")]),
    "restart-keeps-page": ("GMagpie/GalleryService.cpp",
        [("\t\tScalingService::Get().RequestPhoto(_playlist[_index]);", "")]),
    "soft-restart-rebuilds-in-place": ("GMagpie.Core/Renderer.cpp",
        [("ID3D11Texture2D* outputTexture = _ResizeEffects();",
          "ID3D11Texture2D* outputTexture = nullptr;")]),
    "soft-restart-no-session-stop": ("GMagpie.Core/Renderer.cpp",
        [("\t_backendHandshakeFailure.Record(\"Wait for photo chain rebuild\", ERROR_TIMEOUT);",
          "\t_sessionLifetime->RequestStop();\n\t_backendHandshakeFailure.Record(\"Wait for photo chain rebuild\", ERROR_TIMEOUT);")]),
    "soft-restart-before-shortcut": ("GMagpie.Core/Renderer.cpp",
        [("\tif (_photoChainFullRebuild) return _RebuildPhotoChainFull();\n", "")]),
    "soft-restart-applied-and-plan": ("GMagpie.Core/Renderer.cpp",
        [("\t\tsession->Applied(_photoEffectOptionsAll);", "")]),
    "wheel-data-source": ("GMagpie/GalleryService.cpp",
        [("HIWORD(((MSLLHOOKSTRUCT*)lParam)->mouseData)", "GET_WHEEL_DELTA_WPARAM(wParam)")]),
    "wheel-need-focus": ("GMagpie/GalleryService.cpp",
        [("if (delta != 0 && self._IsSessionForeground()) {", "if (delta != 0) {")]),
    "hook-defers-actions": ("GMagpie/GalleryService.cpp",
        [("if (!App::Get().Dispatcher().TryEnqueue([action] { GalleryService::Get()._OnKeyAction(action); })) {",
          "self._OnKeyAction(action);\n\t\t\tif (false) {")]),
    "resume-page-clamped": ("GMagpie/GalleryService.cpp",
        [("PhotoResumeIndex(startIndex, _playlist.size())", "startIndex")]),
    "state-saved-before-reset": ("GMagpie/GalleryService.cpp",
        [("\tif (wasShowing) {\n\t\t_PersistSession(true);\n\t}\n\ttry {", "try {")]),
    "prefetch-follows-direction": ("GMagpie/GalleryService.cpp",
        [("PhotoPrefetchIndex(_index, _playlist.size(), _stepDirection)", "(_index + 1) % _playlist.size()")]),
    "resume-omitted-when-empty": ("GMagpie/AppSettings.cpp",
        [("if (!data._galleryLastFolder.empty()) {", "if (true) {")]),
    "cli-default-interval": ("GMagpie/App.cpp", [("double interval = 0.0;", "double interval = 3.0;")]),
    "ui-default-interval": ("GMagpie/AppSettings.h",
        [("double _galleryInterval = 0.0;", "double _galleryInterval = 5.0;")]),
}

SUMMARY = ("source invariants checked: always-normalize and its order, predicted stage count, "
           "empty chain, photo-switch rebind and rectangle order, first page presented like "
           "any page, event callback not self-revoking, one writer for the photo source "
           "rectangle, stage window released on stop, the stage anchors on the cursor's "
           "monitor, no self-restart, a build-disabled mode falls back to a working one, keys come from the tested map and need focus, held Num6 "
           "toggles once, the picker stays open on choice and never hides itself, the profile effect is never listed twice, RTX VSR is "
           "in the cycled list, restart keeps the page, the photo scene is drawn scaled into the fitted rectangle and copied to a private texture before drawing, overlay windows are ownerless topmost windows (not owned, not layered) re-asserted by a z-order timer, the picker highlight follows the choice, wheel data source and focus gating, "
           "tested cycle index, Delete only ever goes to the Recycle Bin and keeps the position, "
            "Compare shows the page original in photo sessions, the home page mirrors the "
            "slideshow position, "
           "clamped resume, state save order, direction-aware prefetch, config round-trip, "
           "CLI and UI interval defaults")

if __name__ == "__main__":
    if "--self-test" in sys.argv:
        missed = []
        for name, (relative, patches) in REGRESSIONS.items():
            for old, _ in patches:
                assert old in text(relative), f"regression patch for {name} no longer applies"
            _PATCHES[relative] = patches
            caught = any(failure.startswith(name + ":") for failure in run_checks())
            _PATCHES.clear()
            print(f"{'detected' if caught else 'MISSED  '} {name}")
            if not caught:
                missed.append(name)
        run_checks()
        if missed:
            print(f"{len(missed)} regressions not detected: {missed}")
            sys.exit(1)
        print(f"Self-test: all {len(REGRESSIONS)} old defects are caught by these checks.")
        sys.exit(0)

    found = run_checks()
    print(SUMMARY)
    for failure in found:
        print("FAIL " + failure)
    if found:
        sys.exit(1)
    print("Photo gallery source invariants: every defect fixed earlier is still fixed in "
          "the shipped source.")
