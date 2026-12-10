// dupprobe.cpp — захват экрана тем же механизмом, что у Sunshine: DXGI desktop
// duplication (IDXGIOutputDuplication). BitBlt/CopyFromScreen ловит только то, что
// DWM нарисовал в перенаправленную поверхность, а duplication отдаёт ровно тот
// поток кадров, из которого Sunshine кодирует трансляцию — включая чёрные кадры,
// которые на физическом мониторе не видны. Проба пишет CSV: время, событие,
// яркость центра кадра, средняя яркость, метку последнего present.
//
// Сборка (из-под vcvars64): cl /nologo /EHsc /O2 dupprobe.cpp
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <thread>
#include <atomic>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

// 709-подобная яркость пикселя BGRA (magenta ~105, cyan ~179, чёрный ~0)
// --stress: GPU-стрессор, заменяющий в пробе «живую нейронку»: на отдельном
// D3D11-устройстве крутится compute-спин (IntX-цепочки на 512 группах), который
// держит SM загруженными - тот же класс contention, что у инференса, но
// воспроизводимый по щелчку. Останавливается атомарным флагом.
static void StressThread(std::atomic<bool>& stop) {
	ID3D11Device* dev = nullptr;
	ID3D11DeviceContext* ctx = nullptr;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
			nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
		return;
	}
	static const char* SRC =
		"RWStructuredBuffer<uint> Out;\n"
		"[numthreads(1024,1,1)]\n"
		"void main(uint3 id : SV_DispatchThreadID) {\n"
		"\tuint s = id.x * 2654435761u + 17;\n"
		"\tfor (uint i = 0; i < 60000u; ++i) { s = s * 1664525u + 1013904223u; s ^= s >> 7; }\n"
		"\tInterlockedAdd(Out[id.x & 15], s);\n"
		"}\n";
	ID3DBlob* blob = nullptr;
	if (FAILED(D3DCompile(SRC, strlen(SRC), nullptr, nullptr, nullptr,
			"main", "cs_5_0", 0, 0, &blob, nullptr))) {
		dev->Release(); ctx->Release();
		return;
	}
	ID3D11ComputeShader* cs = nullptr;
	dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), 0, &cs);
	blob->Release();
	D3D11_BUFFER_DESC bd{ .ByteWidth = 64, .Usage = D3D11_USAGE_DEFAULT,
		.BindFlags = D3D11_BIND_UNORDERED_ACCESS, .CPUAccessFlags = 0, .MiscFlags = 0 };
	ID3D11Buffer* uavBuf = nullptr;
	dev->CreateBuffer(&bd, nullptr, &uavBuf);
	D3D11_UNORDERED_ACCESS_VIEW_DESC ud{ .Format = DXGI_FORMAT_R32_UINT,
		.ViewDimension = D3D11_UAV_DIMENSION_BUFFER,
		.Buffer = { .FirstElement = 0, .NumElements = 16 } };
	ID3D11UnorderedAccessView* uav = nullptr;
	dev->CreateUnorderedAccessView(uavBuf, &ud, &uav);
	if (cs && uav) {
		while (!stop.load(std::memory_order_relaxed)) {
			ctx->CSSetShader(cs, nullptr, 0);
			ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			ctx->Dispatch(512, 1, 1);
			ctx->Flush();
		}
	}
	uav->Release(); uavBuf->Release(); cs->Release();
	ctx->Release(); dev->Release();
}

static int LumaBGRA(const BYTE* px) {
	return (76 * px[2] + 150 * px[1] + 29 * px[0]) >> 8;
}

// средняя высокочастотная энергия (|dX|+|dY| по яркости, шаг 2 px) в центре 256x256:
// оригинал и нейро-апскейл различаются ей, поэтому чередование кадров
// (мерцание «оригинал ↔ апскейл») видно как осцилляцию этой метрики по кадрам
static int DetailCenter(const BYTE* data, UINT stride, UINT w, UINT h, bool bgra) {
	auto lumAt = [&](UINT x, UINT y) {
		const BYTE* px = data + (size_t)y * stride + (size_t)x * 4;
		return bgra ? LumaBGRA(px) : (76 * px[0] + 150 * px[1] + 29 * px[2]) >> 8;
	};
	const UINT cx0 = w > 288 ? w / 2 - 128 : 0;
	const UINT cx1 = w > 288 ? w / 2 + 128 : w;
	const UINT cy0 = h > 288 ? h / 2 - 128 : 0;
	const UINT cy1 = h > 288 ? h / 2 + 128 : h;
	long sum = 0, count = 0;
	for (UINT y = cy0 + 2; y + 0 < cy1; y += 2) {
		for (UINT x = cx0 + 2; x + 0 < cx1; x += 2) {
			sum += abs(lumAt(x, y) - lumAt(x - 2, y)) + abs(lumAt(x, y) - lumAt(x, y - 2));
			++count;
		}
	}
	return count ? (int)(sum / count) : 0;
}

static void LumaRegion(const BYTE* data, UINT stride, UINT w, UINT h, DXGI_FORMAT fmt,
	int& lumaCenter, int& lumaMean) {
	// формат дупликации обычно BGRA, но на некоторых драйверах бывает RGBA -
	// каналы R/B меняются местами
	const bool bgra = fmt != DXGI_FORMAT_R8G8B8A8_UNORM;
	long sum = 0, count = 0;
	// средняя яркость: сетка с шагом 16 px
	for (UINT y = 0; y < h; y += 16) {
		const BYTE* row = data + (SIZE_T)y * stride;
		for (UINT x = 0; x < w; x += 16) {
			const BYTE* px = row + (size_t)x * 4;
			const int l = bgra ? LumaBGRA(px)
					: (76 * px[0] + 150 * px[1] + 29 * px[2]) >> 8;
			sum += l;
			++count;
		}
	}
	lumaMean = count ? (int)(sum / count) : 0;
	// яркость центра: квадрат 128x128 ровно по середине кадра
	const UINT cx0 = w > 160 ? w / 2 - 64 : 0;
	const UINT cx1 = w > 160 ? w / 2 + 64 : w;
	const UINT cy0 = h > 160 ? h / 2 - 64 : 0;
	const UINT cy1 = h > 160 ? h / 2 + 64 : h;
	sum = 0;
	count = 0;
	for (UINT y = cy0; y < cy1; ++y) {
		const BYTE* row = data + (SIZE_T)y * stride;
		for (UINT x = cx0; x < cx1; ++x) {
			const BYTE* px = row + (size_t)x * 4;
			sum += bgra ? LumaBGRA(px)
				: (76 * px[0] + 150 * px[1] + 29 * px[2]) >> 8;
			++count;
		}
	}
	lumaCenter = count ? (int)(sum / count) : 0;
}

int main(int argc, char** argv) {
	const char* outPath = nullptr;
	int seconds = 12;
	bool stress = false;
	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--out") && i + 1 < argc) {
			outPath = argv[++i];
		} else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
			seconds = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--stress")) {
			stress = true;
		}
	}
	if (!outPath) {
		fputs("usage: dupprobe --out <csv> [--seconds N]\n", stderr);
		return 2;
	}
	FILE* csv = fopen(outPath, "wb");
	if (!csv) {
		fprintf(stderr, "cannot open %s\n", outPath);
		return 2;
	}
	fputs("t_ms,event,luma_center,luma_mean,detail_center,last_present_ms\n", csv);

	ID3D11Device* device = nullptr;
	ID3D11DeviceContext* context = nullptr;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
			D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
			&device, nullptr, &context))) {
		fputs("no d3d11 device\n", stderr);
		return 2;
	}
	IDXGIDevice* dxgiDevice = nullptr;
	device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice);
	IDXGIAdapter* adapter = nullptr;
	dxgiDevice->GetAdapter(&adapter);

	// выход, на котором начало рабочего стола (основной - там окно показа GMagpie)
	IDXGIOutput* output = nullptr;
	for (UINT i = 0; SUCCEEDED(adapter->EnumOutputs(i, &output)); ++i) {
		DXGI_OUTPUT_DESC desc{};
		output->GetDesc(&desc);
		if (desc.DesktopCoordinates.left == 0 && desc.DesktopCoordinates.top == 0) {
			break;
		}
		output->Release();
		output = nullptr;
	}
	if (!output) {
		fputs("no primary output\n", stderr);
		return 2;
	}
	IDXGIOutput1* output1 = nullptr;
	output->QueryInterface(__uuidof(IDXGIOutput1), (void**)&output1);

	IDXGIOutputDuplication* dup = nullptr;
	const ULONGLONG t0 = GetTickCount64();
	auto T = [t0] { return (long long)(GetTickCount64() - t0); };
	if (FAILED(output1->DuplicateOutput(device, &dup))) {
		fprintf(stderr, "DuplicateOutput failed (desktop locked or RDP?)\n");
		return 2;
	}
	fprintf(stderr, "dupprobe: capturing %d s -> %s\n", seconds, outPath);

	std::atomic<bool> stressStop{ false };
	std::thread stressWorker;
	if (stress) {
		stressWorker = std::thread(StressThread, std::ref(stressStop));
		fprintf(stderr, "dupprobe: gpu stress on\n");
	}

	ID3D11Texture2D* staging = nullptr;
	UINT curW = 0, curH = 0;
	DXGI_FORMAT curFmt = DXGI_FORMAT_UNKNOWN;
	int framesCaptured = 0;

	const ULONGLONG deadline = t0 + (ULONGLONG)seconds * 1000;
	while (GetTickCount64() < deadline) {
		DXGI_OUTDUPL_FRAME_INFO info{};
		IDXGIResource* resource = nullptr;
		const HRESULT hr = dup->AcquireNextFrame(200, &info, &resource);
		if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
			continue;  // новый кадр не менялся - дублируем предыдущий не будем
		}
		if (hr == DXGI_ERROR_ACCESS_LOST) {
			// то, на что Sunshine реагирует пересозданием дупликации - в потоке
			// это видимый провал; мёрим, сколько он длится
			fprintf(csv, "%lld,lost,0,0,-1\n", T());
			fflush(csv);
			Sleep(200);
			dup->Release();
			dup = nullptr;
			for (int attempt = 0; attempt < 20 && GetTickCount64() < deadline; ++attempt) {
				if (SUCCEEDED(output1->DuplicateOutput(device, &dup))) {
					break;
				}
				Sleep(250);
			}
			if (!dup) {
				break;
			}
			fprintf(csv, "%lld,recreate,0,0,-1\n", T());
			fflush(csv);
			staging->Release();
			staging = nullptr;
			continue;
		}
		if (FAILED(hr)) {
			fprintf(csv, "%lld,error,0,0,%ld\n", T(), (long)hr);
			fflush(csv);
			break;
		}

		ID3D11Texture2D* frame = nullptr;
		resource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&frame);
		resource->Release();
		if (frame) {
			D3D11_TEXTURE2D_DESC desc{};
			frame->GetDesc(&desc);
			if (!staging || desc.Width != curW || desc.Height != curH || desc.Format != curFmt) {
				if (staging) {
					fprintf(csv, "%lld,mode,%u,%u,-1\n", T(), desc.Width, desc.Height);
					fflush(csv);
					staging->Release();
				}
				D3D11_TEXTURE2D_DESC sd{
					.Width = desc.Width, .Height = desc.Height, .MipLevels = 1, .ArraySize = 1,
					.Format = desc.Format, .SampleDesc = { .Count = 1 },
					.Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ
				};
				device->CreateTexture2D(&sd, nullptr, &staging);
				curW = desc.Width;
				curH = desc.Height;
				curFmt = desc.Format;
			}
			if (staging) {
				context->CopyResource(staging, frame);
				// без Flush блокирующий Map ниже мог бы ждать вечно, а Map с
				// DO_NOT_WAIT не успевал НИ РАЗУ (копия ещё в очереди GPU) -
				// проба видела 0 кадров при живом экране
				context->Flush();
				D3D11_MAPPED_SUBRESOURCE mapped{};
				const HRESULT hrMap = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
				if (SUCCEEDED(hrMap)) {
					int lumaCenter = 0, lumaMean = 0;
					LumaRegion((const BYTE*)mapped.pData, mapped.RowPitch, curW, curH,
						curFmt, lumaCenter, lumaMean);
					const long long presentMs = info.LastPresentTime.QuadPart
						? (long long)(info.LastPresentTime.QuadPart / 10000) : -1;
					const bool bgra = curFmt != DXGI_FORMAT_R8G8B8A8_UNORM;
					const int detail = DetailCenter((const BYTE*)mapped.pData, mapped.RowPitch,
						curW, curH, bgra);
					fprintf(csv, "%lld,frame,%d,%d,%d,%lld\n", T(), lumaCenter, lumaMean,
						detail, presentMs);
					++framesCaptured;
					// строки читают параллельно (эталон ищут поллингом) - без flush
					// хвост CSV отставал бы на буфер stdio
					fflush(csv);
					if (ftell(csv) > 8 * 1024 * 1024) {
						context->Unmap(staging, 0);
						frame->Release();
						dup->ReleaseFrame();
						break;  // защита от разрастания CSV на длинных запусках
					}
					context->Unmap(staging, 0);
				} else {
					fprintf(csv, "%lld,error_map,0,0,%ld\n", T(), (long)hrMap);
				}
			}
			frame->Release();
		}
		dup->ReleaseFrame();
	}
	if (staging) {
		staging->Release();
	}
	stressStop.store(true);
	if (stressWorker.joinable()) {
		stressWorker.join();
	}
	dup->Release();
	output1->Release();
	output->Release();
	adapter->Release();
	dxgiDevice->Release();
	context->Release();
	device->Release();
	fclose(csv);
	fprintf(stderr, "dupprobe: done, %d frames\n", framesCaptured);
	return 0;
}
