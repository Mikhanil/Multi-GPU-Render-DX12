#include "HybridGrassApp.h"

#include "GCommandQueue.h"
#include "Transform.h"
#include "Window.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <map>
#include <stdexcept>
#include <string_view>

namespace
{
    using GrassEmitterType = CrossAdapterGrassEmitter;
    using Path = GrassEmitterType::RenderPath;
    using T = GrassEmitterType::TransferTimestamp;

    const wchar_t* ModeName(Path path)
    {
        switch (path)
        {
        case Path::SingleExpanded: return L"SingleExpanded";
        case Path::MultiExpanded: return L"MultiExpanded";
        case Path::MultiWindField: return L"MultiWindField";
        default: return L"Unknown";
        }
    }

    template <class Duration>
    double Milliseconds(Duration duration)
    {
        return std::chrono::duration<double, std::milli>(duration).count();
    }

    ComPtr<ID3D12Resource> CreateReadback(ID3D12Device& device, UINT64 size)
    {
        const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_READBACK);
        const auto description = CD3DX12_RESOURCE_DESC::Buffer(size);
        ComPtr<ID3D12Resource> buffer;
        ThrowIfFailed(device.CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(buffer.GetAddressOf())));
        return buffer;
    }

    template <class Read>
    void ReadBuffer(ID3D12Resource& buffer, Read&& read)
    {
        void* data = nullptr;
        const D3D12_RANGE range{0, static_cast<SIZE_T>(buffer.GetDesc().Width)};
        ThrowIfFailed(buffer.Map(0, &range, &data));
        read(static_cast<const uint8_t*>(data));
        const D3D12_RANGE written{0, 0};
        buffer.Unmap(0, &written);
    }
}

void HybridGrassApp::TransferQueries::Initialize(const std::shared_ptr<GCommandQueue>& queue, UINT steps)
{
    const UINT queryCount = steps * GrassEmitterType::TimestampCount;
    const auto device = queue->GetDevice()->GetDXDevice();
    D3D12_QUERY_HEAP_DESC queryHeapDesc{};
    queryHeapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    queryHeapDesc.Count = queryCount;
    ThrowIfFailed(device->CreateQueryHeap(&queryHeapDesc, IID_PPV_ARGS(heap.ReleaseAndGetAddressOf())));
    readback = CreateReadback(*device.Get(), UINT64(queryCount) * sizeof(UINT64));
    frequency = queue->GetTimestampFreq();
    calibration.clear();
    Calibrate(queue);
}

void HybridGrassApp::TransferQueries::Calibrate(const std::shared_ptr<GCommandQueue>& queue)
{
    Calibration sample{};
    ThrowIfFailed(queue->GetD3D12CommandQueue()->GetClockCalibration(&sample.gpu, &sample.cpu));
    if (calibration.empty() ||
        (sample.gpu > calibration.back().gpu && sample.cpu > calibration.back().cpu))
        calibration.push_back(sample);
}

double HybridGrassApp::TransferQueries::ToCpuTicks(UINT64 timestamp, UINT64 origin) const
{
    if (calibration.size() < 2)
        throw std::runtime_error("Insufficient clock samples for a calibrated GPU timeline.");
    const auto after = std::upper_bound(
        calibration.begin(), calibration.end(), timestamp,
        [](UINT64 tick, const Calibration& sample) { return tick < sample.gpu; });
    const auto right = std::clamp(after, calibration.begin() + 1, calibration.end() - 1);
    const auto left = right - 1;
    const double ratio = double(right->cpu - left->cpu) / double(right->gpu - left->gpu);
    return double(int64_t(left->cpu) - int64_t(origin)) +
           double(int64_t(timestamp) - int64_t(left->gpu)) * ratio;
}

void HybridGrassApp::TransferQueries::Timestamp(void* context, const GCommandList& commands, UINT index)
{
    auto& timer = *static_cast<TransferQueries*>(context);
    if (timer.step == UINT_MAX)
        return;
    const UINT query = timer.step * GrassEmitterType::TimestampCount + index;
    commands.EndQuery(timer.heap.Get(), query);
    if (index % 2 == 1)
        commands.ResolveQuery(timer.heap.Get(), timer.readback.Get(), query - 1, 2, UINT64(query - 1) * sizeof(UINT64));
}

std::vector<UINT64> HybridGrassApp::TransferQueries::Read(UINT steps) const
{
    std::vector<UINT64> values(size_t(steps) * GrassEmitterType::TimestampCount);
    const D3D12_RANGE readRange{0, values.size() * sizeof(UINT64)};
    ReadBuffer(*readback.Get(), [&](const uint8_t* data) { memcpy(values.data(), data, readRange.End); });
    return values;
}

void HybridGrassApp::EnableGrassTransferBenchmark(bool smoke, bool timeline)
{
    EnablePerformanceSweepMode();
    performanceTestMode = false;
    performanceSweepMode = false;
    transferBenchmark = true;
    transferTimeline = timeline;
    if (smoke)
    {
        transferWarmup = 4;
        transferSamples = 24;
    }
    constexpr Path orders[][3] = {
        {Path::SingleExpanded, Path::MultiExpanded, Path::MultiWindField},
        {Path::MultiExpanded, Path::MultiWindField, Path::SingleExpanded},
        {Path::MultiWindField, Path::SingleExpanded, Path::MultiExpanded},
        {Path::SingleExpanded, Path::MultiWindField, Path::MultiExpanded},
        {Path::MultiWindField, Path::MultiExpanded, Path::SingleExpanded},
    };
    if (timeline)
    {
        for (const Path path : orders[0])
            transferCases.push_back({3, 1, 1, path});
        return;
    }
    for (UINT ssaa = 1; ssaa <= (smoke ? 1u : 2u); ++ssaa)
    {
        for (const int scenario : {0, 3, 4})
        {
            transferCases.push_back({scenario, ssaa, 1, Path::SingleExpanded, TransferCase::ImageReference});
            transferCases.push_back({scenario, ssaa, 2, Path::SingleExpanded, TransferCase::ImageRepeat});
            transferCases.push_back({scenario, ssaa, 1, Path::MultiExpanded, TransferCase::ImageCompare});
            transferCases.push_back({scenario, ssaa, 1, Path::MultiWindField, TransferCase::ImageCompare});
            for (UINT repetition = 0; repetition < (smoke ? 1u : 5u); ++repetition)
            {
                for (const Path path : orders[repetition])
                    transferCases.push_back({scenario, ssaa, repetition + 1, path});
            }
        }
    }
}

void HybridGrassApp::PrepareTransferStage()
{
    if (transferCaseIndex == transferCases.size())
    {
        IsStop = true;
        return;
    }
    Flush();
    transferFrames.clear();
    transferStep = 0;
    transferSlotReads.fill(0);
    const auto& stage = transferCases[transferCaseIndex];
    const auto& scenario = perfScenarios[stage.scenario];
    if (stage.purpose == TransferCase::ImageReference)
        transferImageReferences = {};

    if (transferResultPath.empty())
    {
        transferResultPath = L"grass-transfer-" + std::to_wstring(GetCurrentProcessId()) + L".csv";
        std::wofstream file{std::filesystem::path(transferResultPath)};
        if (!file)
            throw std::runtime_error("Cannot create the grass transfer CSV.");
        file << L"scenario;mode;ssaa;repetition;status;step_id;field_step_id;geometry_step_id;"
                L"present_hresult;present_interval_ms;submit_to_present_ms;simulation_ms;expand_ms;"
                L"export_ms;import_ms;wait_ms;render_ms;copies_per_leg;payload_bytes_per_leg;"
                L"copy_bytes_per_leg;copy_bytes_per_second;unique_updates_per_second;"
                L"gpu1;gpu2;width;height\n";
        transferWidth = MainWindow->GetClientWidth();
        transferHeight = MainWindow->GetClientHeight();
        if (!transferTimeline)
        {
            const auto verificationPath = std::filesystem::path(transferResultPath).replace_extension(L".images.csv");
            std::wofstream verification{verificationPath};
            if (!verification)
                throw std::runtime_error("Cannot create the image verification CSV.");
            verification << L"scenario;ssaa;mode;pass;step_id;status;visible;lod0;lod1;lod2;"
                            L"lod_mismatches;sort_mismatches;rgb_rmse;rgb_rmse_limit\n";
        }
    }
    if (stage.path != Path::SingleExpanded && !CrossAdapterFencesCreated)
    {
        WriteTransferStage(L"unavailable");
        ++transferCaseIndex;
        return;
    }

    cameraOrbitTransform->SetLocalMatrix(cameraOrbitStartMatrix);
    MainWindow->SetVSync(false);
    grassBladeCount = scenario.grassCount;
    grassLod0Distance = scenario.lod0Distance;
    grassLod1Distance = scenario.lod1Distance;
    grassLod0BladeCount = scenario.lod0BladeCount;
    grassLod1BladeCount = scenario.lod1BladeCount;
    grassFieldInfluenceScale = scenario.fieldInfluenceScale;
    grassGpuWindGridResolution = 128;
    grassGpuWindFluid = true;
    antiAliasingPrimePath->SetMultiplier(stage.ssaa, transferWidth, transferHeight);
    try
    {
        ApplyGrassRenderPath(stage.path);
        for (auto* emitter : crossGrassEmitters)
        {
            emitter->SetGrassCount(grassBladeCount);
            emitter->PrepareTransferBenchmark();
        }
    }
    catch (const DxException& error)
    {
        if (stage.path == Path::SingleExpanded || error.ErrorCode == DXGI_ERROR_DEVICE_REMOVED)
            throw;
        logQueue.Push(L"\n" + error.ToString());
        WriteTransferStage(L"unavailable");
        ++transferCaseIndex;
        return;
    }
    if (stage.purpose == TransferCase::Measurement)
    {
        transferPrimaryCompute.Initialize(primeDevice->GetCommandQueue(GQueueType::Compute), transferSamples + 1);
        if (stage.path != Path::SingleExpanded)
            transferSecondaryCompute.Initialize(secondDevice->GetCommandQueue(GQueueType::Compute), transferSamples + 1);
        transferGraphics.Initialize(primeDevice->GetCommandQueue(GQueueType::Graphics), transferSamples + 1);
    }
    transferFrames.reserve(transferWarmup + transferSamples + 1);
    MainWindow->SetWindowTitle(L"Grass transfer | " + std::wstring(ModeName(stage.path)) +
                               L" | SSAA x" + std::to_wstring(stage.ssaa) + L" | " + scenario.name);
    transferStageReady = true;
}

void HybridGrassApp::SubmitTransferCompute()
{
    const Path path = grassRenderPath;
    const auto render = primeDevice->GetCommandQueue(GQueueType::Graphics);
    const auto primary = primeDevice->GetCommandQueue(GQueueType::Compute);
    auto* const emitter = crossGrassEmitters.front();
    const UINT sample = transferStep < transferWarmup ? UINT_MAX : transferStep - transferWarmup;
    transferPrimaryCompute.step = transferSecondaryCompute.step = transferGraphics.step = sample;
    if (transferTimeline && sample != UINT_MAX && sample % 120 == 0)
    {
        transferPrimaryCompute.Calibrate(primary);
        if (path != Path::SingleExpanded)
            transferSecondaryCompute.Calibrate(secondDevice->GetCommandQueue(GQueueType::Compute));
        transferGraphics.Calibrate(render);
    }

    if (path == Path::SingleExpanded)
    {
        primary->Wait(render);
        const auto commands = primary->GetCommandList();
        emitter->Dispatch(commands, TransferQueries::Timestamp, &transferPrimaryCompute);
        currentFrameResource->ComputeFenceValue = primary->ExecuteCommandList(commands);
        render->Wait(primary);
        transferFieldStep = transferGeometryStep = transferStep;
        return;
    }

    const bool fieldOnly = path == Path::MultiWindField;
    const UINT slot = fieldOnly ? transferStep % GrassEmitterType::WindTransferSlotCount : 0;
    const UINT64 token = ++transferFenceSequence;
    const auto secondary = secondDevice->GetCommandQueue(GQueueType::Compute);
    const auto consumer = fieldOnly ? primary : render;
    auto& consumerTiming = fieldOnly ? transferPrimaryCompute : transferGraphics;

    if (transferSlotReads[slot] != 0)
    {
        ThrowIfFailed(secondary->GetD3D12CommandQueue()->Wait(
            secondRenderFence.Get(), transferSlotReads[slot]));
    }
    const auto producerList = secondary->GetCommandList();
    if (fieldOnly)
        emitter->ExportWindField(producerList, slot, TransferQueries::Timestamp, &transferSecondaryCompute);
    else
        emitter->Dispatch(producerList, TransferQueries::Timestamp, &transferSecondaryCompute);
    secondary->ExecuteCommandList(producerList);
    ThrowIfFailed(secondary->GetD3D12CommandQueue()->Signal(secondComputeFence.Get(), token));

    if (fieldOnly)
        primary->Wait(render);
    if (sample != UINT_MAX)
    {
        const auto beforeWait = consumer->GetCommandList();
        TransferQueries::Timestamp(&consumerTiming, *beforeWait, T::WaitBegin);
        consumer->ExecuteCommandList(beforeWait);
    }
    ThrowIfFailed(consumer->GetD3D12CommandQueue()->Wait(primeComputeFence.Get(), token));
    const auto importList = consumer->GetCommandList();
    TransferQueries::Timestamp(&consumerTiming, *importList, T::WaitEnd);
    TransferQueries::Timestamp(&consumerTiming, *importList, T::ImportBegin);
    if (fieldOnly)
        emitter->ImportWindField(importList, slot);
    else
        emitter->ImportExpandedGrass(importList);
    TransferQueries::Timestamp(&consumerTiming, *importList, T::ImportEnd);
    if (fieldOnly)
        emitter->Dispatch(importList, TransferQueries::Timestamp, &transferPrimaryCompute);
    currentFrameResource->ComputeFenceValue = consumer->ExecuteCommandList(importList);
    ThrowIfFailed(consumer->GetD3D12CommandQueue()->Signal(primeRenderFence.Get(), token));
    transferSlotReads[slot] = token;
    if (fieldOnly)
        render->Wait(primary);
    transferFieldStep = transferGeometryStep = transferStep;
}

void HybridGrassApp::RecordTransferFrame(HRESULT result)
{
    transferFrames.push_back(
        {transferFrameStart, PerfClock::now(), result, transferFieldStep, transferGeometryStep});
    const bool valid = result == S_OK && transferFieldStep == transferStep &&
        transferGeometryStep == transferStep && MainWindow->GetClientWidth() == transferWidth &&
        MainWindow->GetClientHeight() == transferHeight;
    const bool verification = transferCases[transferCaseIndex].purpose != TransferCase::Measurement;
    if (valid && ShouldCaptureTransferImage())
        CheckTransferImage();
    ++transferStep;
    const UINT stageFrames = verification ? transferWarmup : transferWarmup + transferSamples + 1;
    if (valid && transferStep < stageFrames)
        return;

    Flush();
    if (transferTimeline && valid)
    {
        transferPrimaryCompute.Calibrate(primeDevice->GetCommandQueue(GQueueType::Compute));
        if (grassRenderPath != Path::SingleExpanded)
            transferSecondaryCompute.Calibrate(secondDevice->GetCommandQueue(GQueueType::Compute));
        transferGraphics.Calibrate(primeDevice->GetCommandQueue(GQueueType::Graphics));
    }
    if (!verification || !valid)
        WriteTransferStage(valid ? L"ok" : L"invalid");
    ++transferCaseIndex;
    transferStageReady = false;
    if (!valid)
    {
        transferBenchmarkFailed = true;
        IsStop = true;
    }
}

bool HybridGrassApp::ShouldCaptureTransferImage() const
{
    return transferCases[transferCaseIndex].purpose != TransferCase::Measurement &&
           (transferStep + 1 == transferWarmup / 2 || transferStep + 1 == transferWarmup);
}

void HybridGrassApp::CaptureTransferImage(const std::shared_ptr<GCommandList>& commands)
{
    auto* const emitter = crossGrassEmitters.front();
    const auto device = primeDevice->GetDXDevice();
    const auto backBuffer = MainWindow->GetCurrentBackBuffer().GetD3D12Resource();
    const auto backBufferDescription = backBuffer->GetDesc();
    if (backBufferDescription.Format != DXGI_FORMAT_R8G8B8A8_UNORM)
        throw std::runtime_error("Unsupported swap chain format for grass validation.");
    UINT64 imageBytes = 0;
    device->GetCopyableFootprints(&backBufferDescription, 0, 1, 0, &transferImageFootprint,
                                  nullptr, nullptr, &imageBytes);
    transferImageReadback = CreateReadback(*device.Get(), imageBytes);
    commands->TransitionBarrier(backBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands->FlushResourceBarriers();
    const auto commandList = commands->GetGraphicsCommandList();
    const CD3DX12_TEXTURE_COPY_LOCATION imageSource(backBuffer.Get(), 0);
    const CD3DX12_TEXTURE_COPY_LOCATION imageTarget(transferImageReadback.Get(), transferImageFootprint);
    commandList->CopyTextureRegion(&imageTarget, 0, 0, 0, &imageSource, nullptr);

    const auto copy = [&](const GBuffer& source)
    {
        const auto resource = source.GetD3D12Resource();
        const auto size = resource->GetDesc().Width;
        auto readback = CreateReadback(*device.Get(), size);
        commands->TransitionBarrier(source, D3D12_RESOURCE_STATE_COPY_SOURCE);
        commands->FlushResourceBarriers();
        commandList->CopyBufferRegion(readback.Get(), 0, resource.Get(), 0, size);
        return readback;
    };
    transferVerticesReadback = copy(emitter->GetTransferVertices());
    transferSortReadback = copy(emitter->GetTransferSortOrder());
}

void HybridGrassApp::CheckTransferImage()
{
    const auto render = primeDevice->GetCommandQueue(GQueueType::Graphics);
    render->WaitForFenceValue(currentFrameResource->PrimeRenderFenceValue);
    TransferImage image;
    const UINT pixelRowBytes = transferWidth * 4;
    image.pixels.resize(size_t(pixelRowBytes) * transferHeight);
    ReadBuffer(*transferImageReadback.Get(), [&](const uint8_t* data)
    {
        for (UINT y = 0; y < transferHeight; ++y)
            memcpy(image.pixels.data() + size_t(y) * pixelRowBytes,
                   data + size_t(y) * transferImageFootprint.Footprint.RowPitch, pixelRowBytes);
    });

    const auto count = crossGrassEmitters.front()->GetTransferInstanceCount();
    image.lodByInstance.resize(count, -1);
    std::array<UINT, 3> lodCounts{};
    ReadBuffer(*transferVerticesReadback.Get(), [&](const uint8_t* data)
    {
        const auto* vertices = reinterpret_cast<const GrassRenderVertex*>(data);
        for (UINT i = 0; i < count; ++i)
        {
            const auto& header = vertices[size_t(i) * GrassEmitterType::GetVerticesPerInstance()];
            if (header.ExtraPad0 > 0 && header.ExtraData.x >= 0 && header.ExtraData.x <= 2)
            {
                const int lod = static_cast<int>(header.ExtraData.x);
                image.lodByInstance[i] = static_cast<int8_t>(lod);
                ++lodCounts[lod];
            }
        }
    });
    const auto sortEntries = transferSortReadback->GetDesc().Width / (2 * sizeof(UINT));
    ReadBuffer(*transferSortReadback.Get(), [&](const uint8_t* data)
    {
        const auto* entries = reinterpret_cast<const UINT*>(data);
        for (size_t i = 0; i < sortEntries; ++i)
        {
            const UINT index = entries[i * 2];
            if (index < count && image.lodByInstance[index] >= 0)
                image.sortOrder.push_back(index);
        }
    });
    transferImageReadback.Reset();
    transferVerticesReadback.Reset();
    transferSortReadback.Reset();

    const UINT visible = lodCounts[0] + lodCounts[1] + lodCounts[2];
    const auto& stage = transferCases[transferCaseIndex];
    auto& reference = transferImageReferences[transferStep + 1 == transferWarmup ? 1 : 0];
    const wchar_t* status = L"reference";
    double rmse = 0;
    size_t lodMismatches = 0;
    size_t sortMismatches = 0;
    if (stage.purpose == TransferCase::ImageReference)
    {
        reference.image = std::move(image);
    }
    else
    {
        double sumSquared = 0;
        for (size_t i = 0; i < image.pixels.size(); i += 4)
        {
            for (size_t channel = 0; channel < 3; ++channel)
            {
                const int diff = int(image.pixels[i + channel]) - int(reference.image.pixels[i + channel]);
                sumSquared += diff * diff;
            }
        }
        rmse = std::sqrt(sumSquared / (image.pixels.size() / 4 * 3));
        for (size_t i = 0; i < count; ++i)
            lodMismatches += image.lodByInstance[i] != reference.image.lodByInstance[i];
        const size_t common = std::min(image.sortOrder.size(), reference.image.sortOrder.size());
        sortMismatches = std::max(image.sortOrder.size(), reference.image.sortOrder.size()) - common;
        for (size_t i = 0; i < common; ++i)
            sortMismatches += image.sortOrder[i] != reference.image.sortOrder[i];
        const bool sameGeometry = visible > 0 && image.sortOrder.size() == visible &&
                                  lodMismatches == 0 && sortMismatches == 0;
        if (stage.purpose == TransferCase::ImageRepeat)
        {
            // Set the limit before inspecting the cross-adapter results. One 8-bit
            // code value allows for rounding when the repeat has no pixel variance.
            reference.rmseLimit = std::max(1.0, 2.0 * rmse);
            reference.repeatPassed = sameGeometry;
        }
        status = reference.repeatPassed && sameGeometry && rmse <= reference.rmseLimit ? L"pass" : L"fail";
    }
    const auto path = std::filesystem::path(transferResultPath).replace_extension(L".images.csv");
    std::wofstream file{path, std::ios::app};
    if (!file)
        throw std::runtime_error("Cannot write the image verification CSV.");
    file.imbue(std::locale::classic());
    file << std::fixed << std::setprecision(6)
         << perfScenarios[stage.scenario].name << L';' << stage.ssaa << L';' << ModeName(stage.path)
         << L';' << stage.repetition << L';' << transferStep << L';' << status << L';' << visible
         << L';' << lodCounts[0] << L';' << lodCounts[1] << L';' << lodCounts[2] << L';' << lodMismatches
         << L';' << sortMismatches << L';' << rmse << L';' << reference.rmseLimit << L'\n';
}

void HybridGrassApp::WriteTransferTimeline(const std::vector<UINT64>& primary,
                                           const std::vector<UINT64>& secondary,
                                           const std::vector<UINT64>& graphics) const
{
    const auto path = transferCases[transferCaseIndex].path;
    const auto output = std::filesystem::path(transferResultPath).replace_extension(
        std::wstring(ModeName(path)) + L".trace.json");
    std::wofstream file{output};
    if (!file)
        throw std::runtime_error("Cannot write the grass transfer GPU timeline.");
    file.imbue(std::locale::classic());
    file << std::fixed << std::setprecision(3) << L"{\"traceEvents\":[";
    LARGE_INTEGER qpcFrequency{};
    QueryPerformanceFrequency(&qpcFrequency);
    const UINT64 origin = transferGraphics.calibration.front().cpu;
    bool first = true;
    const auto write = [&](const wchar_t* label, const TransferQueries& queries,
                           const std::vector<UINT64>& ticks, UINT queue, UINT sample, UINT begin)
    {
        const UINT index = sample * GrassEmitterType::TimestampCount + begin;
        const double tickRate = 1e6 / qpcFrequency.QuadPart;
        const double start = queries.ToCpuTicks(ticks[index], origin) * tickRate;
        const double duration = queries.ToCpuTicks(ticks[index + 1], origin) * tickRate - start;
        if (!first)
            file << L',';
        first = false;
        file << L"\n{\"name\":\"" << label << L"\",\"ph\":\"X\",\"pid\":1,\"tid\":"
             << queue << L",\"ts\":" << start << L",\"dur\":" << duration
             << L",\"args\":{\"step\":" << sample + transferWarmup << L"}}";
    };
    const bool fieldOnly = path == Path::MultiWindField;
    const bool cross = path != Path::SingleExpanded;
    for (UINT sample = 0; sample < transferSamples; ++sample)
    {
        if (cross)
        {
            write(L"Wind simulation", transferSecondaryCompute, secondary, 2, sample, T::SimulationBegin);
            write(L"Export", transferSecondaryCompute, secondary, 2, sample, T::ExportBegin);
            const auto& consumer = fieldOnly ? transferPrimaryCompute : transferGraphics;
            const auto& consumerTicks = fieldOnly ? primary : graphics;
            write(L"Wait for transfer", consumer, consumerTicks, fieldOnly ? 1 : 0, sample, T::WaitBegin);
            write(L"Import", consumer, consumerTicks, fieldOnly ? 1 : 0, sample, T::ImportBegin);
        }
        else
            write(L"Wind simulation", transferPrimaryCompute, primary, 1, sample, T::SimulationBegin);
        if (path == Path::MultiExpanded)
            write(L"Expand", transferSecondaryCompute, secondary, 2, sample, T::ExpandBegin);
        else
            write(L"Expand", transferPrimaryCompute, primary, 1, sample, T::ExpandBegin);
        write(L"Render", transferGraphics, graphics, 0, sample, T::RenderBegin);
    }
    file << L"\n]}\n";
}

void HybridGrassApp::WriteTransferStage(const wchar_t* status)
{
    auto& stage = transferCases[transferCaseIndex];
    if (stage.purpose != TransferCase::Measurement)
    {
        const auto path = std::filesystem::path(transferResultPath).replace_extension(L".images.csv");
        std::wofstream verification{path, std::ios::app};
        verification << perfScenarios[stage.scenario].name << L';' << stage.ssaa << L';'
                     << ModeName(stage.path) << L';' << stage.repetition << L";;" << status << L";;;;;;;;\n";
        return;
    }
    std::wofstream file{std::filesystem::path(transferResultPath), std::ios::app};
    if (!file)
        throw std::runtime_error("Cannot write the grass transfer CSV.");
    file.imbue(std::locale::classic());
    file << std::fixed << std::setprecision(6);
    const auto prefix = [&]
    {
        file << perfScenarios[stage.scenario].name << L';' << ModeName(stage.path) << L';'
             << stage.ssaa << L';' << stage.repetition << L';' << status;
    };
    const auto suffix = [&]
    {
        file << L';' << primeDevice->GetName() << L';' << secondDevice->GetName()
             << L';' << transferWidth << L';' << transferHeight << L'\n';
    };
    if (std::wstring_view(status) != L"ok")
    {
        prefix();
        if (transferFrames.empty())
            file << L";;;;";
        else
        {
            const auto& frame = transferFrames.back();
            file << L';' << transferStep - 1 << L';' << frame.fieldStep << L';' << frame.geometryStep
                 << L';' << frame.result;
        }
        for (int i = 0; i < 13; ++i)
            file << L';';
        suffix();
        return;
    }
    const bool cross = stage.path != Path::SingleExpanded;
    const bool fieldOnly = stage.path == Path::MultiWindField;
    const auto primary = transferPrimaryCompute.Read(transferSamples);
    const auto secondary = cross ? transferSecondaryCompute.Read(transferSamples) : std::vector<UINT64>{};
    const auto graphics = transferGraphics.Read(transferSamples);
    if (transferTimeline)
        WriteTransferTimeline(primary, secondary, graphics);
    const auto duration = [](const std::vector<UINT64>& ticks, UINT64 frequency, UINT sample, UINT start)
    {
        const auto index = sample * GrassEmitterType::TimestampCount + start;
        return double(ticks[index + 1] - ticks[index]) * 1000.0 / double(frequency);
    };
    const auto computeTime = [&](bool onSecondary, UINT sample, UINT start)
    {
        return onSecondary ? duration(secondary, transferSecondaryCompute.frequency, sample, start)
                           : duration(primary, transferPrimaryCompute.frequency, sample, start);
    };
    const auto graphicsTime = [&](UINT sample, UINT start)
    {
        return duration(graphics, transferGraphics.frequency, sample, start);
    };
    const auto* emitter = crossGrassEmitters.front();
    const auto payload = emitter->TransferPayloadBytes();
    const auto copyBytes = emitter->TransferCopyBytes();
    for (UINT sample = 0; sample < transferSamples; ++sample)
    {
        const UINT step = transferWarmup + sample;
        const auto& frame = transferFrames[step];
        const double interval = Milliseconds(transferFrames[step + 1].presented - frame.presented);
        const double latency = Milliseconds(frame.presented - frame.submitted);
        prefix();
        file << L';' << step << L';' << frame.fieldStep << L';' << frame.geometryStep << L';' << frame.result
             << L';' << interval << L';' << latency << L';' << computeTime(cross, sample, T::SimulationBegin)
             << L';' << computeTime(cross && !fieldOnly, sample, T::ExpandBegin)
             << L';' << (cross ? computeTime(true, sample, T::ExportBegin) : 0)
             << L';' << (fieldOnly ? computeTime(false, sample, T::ImportBegin) :
                         cross ? graphicsTime(sample, T::ImportBegin) : 0)
             << L';' << (fieldOnly ? computeTime(false, sample, T::WaitBegin) :
                         cross ? graphicsTime(sample, T::WaitBegin) : 0)
             << L';' << graphicsTime(sample, T::RenderBegin)
             << L';' << (fieldOnly ? 1 : cross ? 2 : 0)
             << L';' << payload << L';' << copyBytes << L';' << 1000.0 * copyBytes / interval
             << L';' << 1000.0 / interval;
        suffix();
    }
    stage.measuredSeconds = std::chrono::duration<double>(
        transferFrames.back().presented - transferFrames[transferWarmup].presented).count();
}

void HybridGrassApp::WriteTransferFpsSummary() const
{
    struct FpsSamples
    {
        UINT runs = 0;
        double seconds = 0.0;
    };
    using ScenarioSamples = std::array<FpsSamples, static_cast<size_t>(Path::Count)>;
    std::map<std::pair<UINT, int>, ScenarioSamples> byScenario;
    for (const auto& stage : transferCases)
    {
        if (stage.purpose != TransferCase::Measurement || stage.measuredSeconds <= 0.0)
            continue;
        auto& samples = byScenario[{stage.ssaa, stage.scenario}][static_cast<size_t>(stage.path)];
        ++samples.runs;
        samples.seconds += stage.measuredSeconds;
    }

    const auto output = std::filesystem::path(transferResultPath).replace_extension(L".fps.csv");
    std::wofstream file{output};
    if (!file)
        throw std::runtime_error("Cannot write the grass transfer FPS summary.");
    file.imbue(std::locale::classic());
    file << L"Scenario;SSAA;Single-GPU Avg FPS;Multi-GPU (vertices) Avg FPS;"
            L"Multi-GPU (vertices) vs Single-GPU [%];Multi-GPU (wind field) Avg FPS;"
            L"Multi-GPU (wind field) vs Single-GPU [%];Single-GPU runs;Multi-GPU (vertices) runs;"
            L"Multi-GPU (wind field) runs\n";
    file << std::fixed << std::setprecision(2);
    const auto average = [this](const FpsSamples& samples)
    {
        return samples.runs > 0 ? double(transferSamples) * samples.runs / samples.seconds : 0.0;
    };
    for (const auto& [key, samples] : byScenario)
    {
        const auto [ssaa, scenario] = key;
        const auto& single = samples[static_cast<size_t>(Path::SingleExpanded)];
        const auto& vertices = samples[static_cast<size_t>(Path::MultiExpanded)];
        const auto& field = samples[static_cast<size_t>(Path::MultiWindField)];
        const double singleFps = average(single);
        file << perfScenarios[scenario].name << L';' << ssaa << L';';
        if (single.runs > 0)
            file << singleFps;
        for (const auto* multi : {&vertices, &field})
        {
            const double multiFps = average(*multi);
            file << L';';
            if (multi->runs > 0)
                file << multiFps;
            file << L';';
            if (single.runs > 0 && multi->runs > 0)
                file << std::showpos << 100.0 * (multiFps / singleFps - 1.0) << std::noshowpos;
        }
        file << L';' << single.runs << L';' << vertices.runs << L';' << field.runs << L'\n';
    }
}
