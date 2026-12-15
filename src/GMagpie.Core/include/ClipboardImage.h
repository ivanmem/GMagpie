#pragma once
#include <filesystem>

namespace GMagpie {

// Картинка из буфера обмена для показа в апскейлере (Ctrl+V в главном окне).
// Есть ли в буфере картинка (PNG / CF_DIB / CF_DIBV5 / CF_BITMAP).
// `IsClipboardFormatAvailable` буфер не открывает и не блокируется.
bool ClipboardHasImage() noexcept;
// Расширение файла, который запишет SaveClipboardImageToFile: ".png", если
// в буфере есть PNG, иначе ".bmp" (DIB собирается в BMP-файл).
const wchar_t* ClipboardImageExtension() noexcept;
// Сохранить картинку из буфера в файл по заданному пути. Только UI-поток:
// короткий retry OpenClipboard, отказ при занятости. PNG пишется как есть
// (HGLOBAL или IStream), DIB/BITMAP — BMP с непрозрачной альфой. Если
// фактический формат не совпал с расширением пути, файл переименовывается
// под фактический формат, а path обновляется.
bool SaveClipboardImageToFile(std::filesystem::path& path) noexcept;

}
