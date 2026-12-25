#include "HybridGrassApp.h"

#include "GCommandQueue.h"
#include "GrassTransferWorkbook.h"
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
        case Path::MultiWindFieldCull: return L"MultiWindFieldCull";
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
    constexpr std::array paths{Path::SingleExpanded, Path::MultiWindField, Path::MultiWindFieldCull};
    if (timeline)
    {
        for (const Path path : paths)
            transferCases.push_back({3, 1, 1, path});
        return;
    }
    for (UINT ssaa = 1; ssaa <= (smoke ? 1u : 2u); ++ssaa)
    {
        for (const int scenario : {0, 3, 4})
        {
            transferCases.push_back({scenario, ssaa, 1, Path::SingleExpanded, TransferCase::ImageReference});
            transferCases.push_back({scenario, ssaa, 2, Path::SingleExpanded, TransferCase::ImageRepeat});
            transferCases.push_back({scenario, ssaa, 1, Path::MultiWindField, TransferCase::ImageCompare});
            transferCases.push_back({scenario, ssaa, 1, Path::MultiWindFieldCull, TransferCase::ImageCompare});
            for (UINT repetition = 0; repetition < (smoke ? 1u : 5u); ++repetition)
            {
                for (size_t offset = 0; offset < paths.size(); ++offset)
                    transferCases.push_back({scenario, ssaa, repetition + 1, paths[(repetition + offset) % paths.size()]});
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
    {
        transferImageReferences = {};
        transferWindImageReferences = {};
    }

    if (transferResultPath.empty())
    {
        if (MainWindow->GetClientWidth() <= 0 || MainWindow->GetClientHeight() <= 0)
            throw std::runtime_error("The grass transfer benchmark requires a nonzero client area.");
        transferWidth = MainWindow->GetClientWidth();
        transferHeight = MainWindow->GetClientHeight();
        transferResultPath = BenchmarkAdapterPairName() + L"-grass-transfer-" +
            std::to_wstring(GetCurrentProcessId()) + L".xlsx";
    }
    if (stage.path != Path::SingleExpanded && !CrossAdapterFencesCreated)
    {
        transferBenchmarkFailed = true;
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
        transferBenchmarkFailed = true;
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

    const bool fieldOnly = GrassEmitterType::UsesWindTransfer(path);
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
    const size_t snapshot = transferStep + 1 == transferWarmup ? 1 : 0;
    const bool classified = stage.path == Path::MultiWindFieldCull;
    auto& reference = classified ? transferWindImageReferences[snapshot] : transferImageReferences[snapshot];
    const wchar_t* status = L"reference";
    double rmse = 0;
    size_t lodMismatches = 0;
    size_t sortMismatches = 0;
    if (stage.purpose == TransferCase::ImageReference)
    {
        reference.image = std::move(image);
    }
    else if (reference.image.pixels.empty())
    {
        status = L"unavailable";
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
    transferImageChecks.push_back({transferCaseIndex, transferStep, status, visible,
                                   {lodCounts[0], lodCounts[1], lodCounts[2]}, lodMismatches,
                                   sortMismatches, rmse, reference.rmseLimit});
    if (stage.path == Path::MultiWindField)
    {
        // Compare both paths using the same wind solver and adapter.
        transferWindImageReferences[snapshot] = {std::move(image), 1.0, true};
    }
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
    const bool fieldOnly = GrassEmitterType::UsesWindTransfer(path);
    const bool cross = path != Path::SingleExpanded;
    for (UINT sample = 0; sample < transferSamples; ++sample)
    {
        if (cross)
        {
            write(L"Wind simulation", transferSecondaryCompute, secondary, 2, sample, T::SimulationBegin);
            if (path == Path::MultiWindFieldCull)
                write(L"LOD and culling", transferSecondaryCompute, secondary, 2, sample, T::ClassifyBegin);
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
    stage.status = status;
    if (std::wstring_view(status) != L"ok" && !transferFrames.empty())
    {
        const auto& frame = transferFrames.back();
        logQueue.Push(L"\nGrass transfer invalid: " + std::wstring(ModeName(stage.path)) +
            L", step " + std::to_wstring(transferStep - 1) +
            L", Present HRESULT " + std::to_wstring(frame.result) +
            L", field step " + std::to_wstring(frame.fieldStep) +
            L", geometry step " + std::to_wstring(frame.geometryStep) +
            L", client size " + std::to_wstring(MainWindow->GetClientWidth()) +
            L" x " + std::to_wstring(MainWindow->GetClientHeight()));
    }
    if (stage.purpose != TransferCase::Measurement || std::wstring_view(status) != L"ok")
        return;

    const bool cross = GrassEmitterType::UsesWindTransfer(stage.path);
    const bool classified = stage.path == Path::MultiWindFieldCull;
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
        stage.metrics.push_back({interval, latency, computeTime(cross, sample, T::SimulationBegin),
            classified ? computeTime(true, sample, T::ClassifyBegin) : 0,
            computeTime(false, sample, T::ExpandBegin), cross ? computeTime(true, sample, T::ExportBegin) : 0,
            cross ? computeTime(false, sample, T::ImportBegin) : 0,
            cross ? computeTime(false, sample, T::WaitBegin) : 0,
            graphicsTime(sample, T::RenderBegin), payload, copyBytes});
    }
    stage.measuredSeconds = std::chrono::duration<double>(
        transferFrames.back().presented - transferFrames[transferWarmup].presented).count();
}

void HybridGrassApp::WriteTransferWorkbook() const
{
    using GrassTransferWorkbook::Sheet;
    struct RunPair
    {
        const TransferCase* single = nullptr;
        const TransferCase* wind = nullptr;
        const TransferCase* windCull = nullptr;
    };
    using Runs = std::map<UINT, RunPair>;
    std::map<std::pair<UINT, int>, Runs> scenarios;
    for (const auto& stage : transferCases)
    {
        if (stage.purpose != TransferCase::Measurement)
            continue;
        auto& pair = scenarios[{stage.ssaa, stage.scenario}][stage.repetition];
        switch (stage.path)
        {
        case Path::SingleExpanded: pair.single = &stage; break;
        case Path::MultiWindField: pair.wind = &stage; break;
        case Path::MultiWindFieldCull: pair.windCull = &stage; break;
        }
    }

    Sheet summary(18);
    Sheet frames(26);
    Sheet comparison(17);
    const auto headings = [](Sheet& sheet, std::initializer_list<const wchar_t*> labels)
    {
        sheet.BeginRow();
        for (const auto* label : labels)
            sheet.Text(label, true);
        sheet.EndRow();
    };
    headings(summary, {L"Scenario", L"SSAA", L"Single GPU FPS", L"Multi GPU wind FPS",
        L"FPS change (%)", L"Paired runs", L"Planned pairs", L"Single GPU completed", L"Multi GPU completed",
        L"Grass count", L"LOD0 distance", L"LOD1 distance", L"LOD0 blades", L"LOD1 blades",
        L"Wind influence", L"Single GPU time (s)", L"Multi GPU time (s)", L"Image checks"});
    headings(frames, {L"Scenario", L"SSAA", L"Run", L"Simulation step", L"Single GPU status",
        L"Multi GPU status", L"Single present (ms)", L"Multi present (ms)", L"Present change (ms)",
        L"Single latency (ms)", L"Multi latency (ms)", L"Single wind (ms)", L"Multi wind (ms)",
        L"Single expand (ms)", L"Multi expand (ms)", L"Single render (ms)", L"Multi render (ms)",
        L"Multi export (ms)", L"Multi import (ms)", L"Multi wait (ms)", L"Multi payload bytes",
        L"Multi copy bytes", L"Multi copy bytes/s", L"Single FPS", L"Multi FPS", L"FPS change (%)"});
    headings(comparison, {L"Scenario", L"SSAA", L"Mode", L"Completed runs", L"Paired runs", L"Planned pairs",
        L"Image checks", L"FPS", L"FPS vs wind (%)", L"iGPU wind (ms)", L"iGPU LOD and culling (ms)",
        L"dGPU expand (includes baseline LOD/culling, ms)", L"Export (ms)", L"Wait for transfer (ms)",
        L"Import (ms)", L"Render (ms)",
        L"Copy bytes per leg"});
    constexpr std::array comparisonMetrics{
        &TransferFrameMetrics::simulationMs, &TransferFrameMetrics::classifyMs, &TransferFrameMetrics::expandMs,
        &TransferFrameMetrics::exportMs, &TransferFrameMetrics::waitMs, &TransferFrameMetrics::importMs,
        &TransferFrameMetrics::renderMs};
    struct ComparisonTotals
    {
        unsigned completed = 0;
        size_t samples = 0;
        double seconds = 0;
        UINT64 bytes = 0;
        std::array<double, comparisonMetrics.size()> times{};

        void Add(const TransferCase& stage, const decltype(comparisonMetrics)& metrics)
        {
            samples += stage.metrics.size();
            seconds += stage.measuredSeconds;
            bytes = stage.metrics.front().copyBytes;
            for (const auto& frame : stage.metrics)
                for (size_t i = 0; i < metrics.size(); ++i)
                    times[i] += frame.*metrics[i];
        }
    };
    for (const auto& [key, runs] : scenarios)
    {
        const auto [ssaa, scenario] = key;
        const auto& settings = perfScenarios[scenario];
        unsigned singleRuns = 0, windRuns = 0, pairedRuns = 0;
        double singleSeconds = 0, windSeconds = 0;
        ComparisonTotals windTotals, cullTotals;
        unsigned windPairs = 0;
        for (const auto& [repetition, pair] : runs)
        {
            const auto& single = *pair.single;
            const auto& wind = *pair.wind;
            const auto& cull = *pair.windCull;
            windTotals.completed += wind.measuredSeconds > 0;
            cullTotals.completed += cull.measuredSeconds > 0;
            if (wind.measuredSeconds > 0 && cull.measuredSeconds > 0)
            {
                ++windPairs;
                windTotals.Add(wind, comparisonMetrics);
                cullTotals.Add(cull, comparisonMetrics);
            }
            singleRuns += single.measuredSeconds > 0;
            windRuns += wind.measuredSeconds > 0;
            if (single.measuredSeconds > 0 && wind.measuredSeconds > 0)
            {
                ++pairedRuns;
                singleSeconds += single.measuredSeconds;
                windSeconds += wind.measuredSeconds;
            }

            const size_t count = std::max(single.metrics.size(), wind.metrics.size());
            const bool attempted = std::wstring_view(single.status) != L"not run" ||
                                   std::wstring_view(wind.status) != L"not run";
            for (size_t sample = 0; sample < std::max(count, size_t(attempted)); ++sample)
            {
                const auto* a = sample < single.metrics.size() ? &single.metrics[sample] : nullptr;
                const auto* b = sample < wind.metrics.size() ? &wind.metrics[sample] : nullptr;
                frames.BeginRow();
                frames.Text(settings.name);
                frames.Number(ssaa);
                frames.Number(repetition);
                if (a || b)
                    frames.Number(transferWarmup + sample);
                else
                    frames.Blank();
                frames.Text(single.status);
                frames.Text(wind.status);
                const auto write = [&](const auto* data, auto member)
                {
                    if (data)
                        frames.Number(data->*member);
                    else
                        frames.Blank();
                };
                const auto compare = [&](auto member)
                {
                    write(a, member);
                    write(b, member);
                };
                compare(&TransferFrameMetrics::presentIntervalMs);
                if (a && b)
                    frames.Number(b->presentIntervalMs - a->presentIntervalMs);
                else
                    frames.Blank();
                compare(&TransferFrameMetrics::submitToPresentMs);
                compare(&TransferFrameMetrics::simulationMs);
                compare(&TransferFrameMetrics::expandMs);
                compare(&TransferFrameMetrics::renderMs);
                write(b, &TransferFrameMetrics::exportMs);
                write(b, &TransferFrameMetrics::importMs);
                write(b, &TransferFrameMetrics::waitMs);
                write(b, &TransferFrameMetrics::payloadBytes);
                write(b, &TransferFrameMetrics::copyBytes);
                if (b && b->presentIntervalMs > 0)
                    frames.Number(1000.0 * b->copyBytes / b->presentIntervalMs);
                else
                    frames.Blank();
                if (a && a->presentIntervalMs > 0)
                    frames.Number(1000.0 / a->presentIntervalMs);
                else
                    frames.Blank();
                if (b && b->presentIntervalMs > 0)
                    frames.Number(1000.0 / b->presentIntervalMs);
                else
                    frames.Blank();
                if (a && b && a->presentIntervalMs > 0 && b->presentIntervalMs > 0)
                    frames.Number(100.0 * (a->presentIntervalMs / b->presentIntervalMs - 1.0));
                frames.EndRow();
            }
        }

        summary.BeginRow();
        summary.Text(settings.name);
        summary.Number(ssaa);
        if (pairedRuns)
        {
            summary.Number(double(transferSamples) * pairedRuns / singleSeconds);
            summary.Number(double(transferSamples) * pairedRuns / windSeconds);
            summary.Number(100.0 * (singleSeconds / windSeconds - 1.0));
        }
        else
        {
            summary.Blank();
            summary.Blank();
            summary.Blank();
        }
        summary.Number(pairedRuns);
        summary.Number(runs.size());
        summary.Number(singleRuns);
        summary.Number(windRuns);
        summary.Number(settings.grassCount);
        summary.Number(settings.lod0Distance);
        summary.Number(settings.lod1Distance);
        summary.Number(settings.lod0BladeCount);
        summary.Number(settings.lod1BladeCount);
        summary.Number(settings.fieldInfluenceScale);
        summary.Number(singleSeconds);
        summary.Number(windSeconds);
        unsigned passedChecks = 0;
        unsigned passedCullChecks = 0;
        bool failedCheck = false;
        bool failedCullCheck = false;
        for (const auto& check : transferImageChecks)
        {
            const auto& stage = transferCases[check.caseIndex];
            if (stage.ssaa != ssaa || stage.scenario != scenario || stage.purpose == TransferCase::ImageReference)
                continue;
            if (stage.path == Path::MultiWindFieldCull)
            {
                passedCullChecks += std::wstring_view(check.status) == L"pass";
                failedCullCheck |= std::wstring_view(check.status) == L"fail";
            }
            else
            {
                passedChecks += std::wstring_view(check.status) == L"pass";
                failedCheck |= std::wstring_view(check.status) == L"fail";
            }
        }
        summary.Text(transferTimeline ? L"not scheduled" : failedCheck ? L"fail" : passedChecks == 4 ? L"pass" : L"incomplete");
        summary.EndRow();

        for (const Path path : {Path::MultiWindField, Path::MultiWindFieldCull})
        {
            const bool cull = path == Path::MultiWindFieldCull;
            const auto& totals = cull ? cullTotals : windTotals;
            comparison.BeginRow();
            comparison.Text(settings.name);
            comparison.Number(ssaa);
            comparison.Text(ModeName(path));
            comparison.Number(totals.completed);
            comparison.Number(windPairs);
            comparison.Number(runs.size());
            comparison.Text(!cull ? L"reference" : transferTimeline ? L"not scheduled" :
                            failedCullCheck ? L"fail" : passedCullChecks == 2 ? L"pass" : L"incomplete");
            if (windPairs)
            {
                comparison.Number(totals.samples / totals.seconds);
                comparison.Number(100.0 * (windTotals.seconds / totals.seconds - 1.0));
                for (size_t i = 0; i < comparisonMetrics.size(); ++i)
                {
                    if (!cull && comparisonMetrics[i] == &TransferFrameMetrics::classifyMs)
                        comparison.Blank(); // Baseline LOD and culling are included in expand.
                    else
                        comparison.Number(totals.times[i] / totals.samples);
                }
                comparison.Number(totals.bytes);
            }
            comparison.EndRow();
        }
    }

    summary.BeginRow();
    summary.EndRow();
    headings(summary, {L"Render / Single GPU", primeDevice->GetName().c_str()});
    headings(summary, {L"Multi GPU wind adapter", secondDevice->GetName().c_str()});
    headings(summary, {L"Width", L"Height", L"Warm-up frames", L"Samples per run"});
    summary.BeginRow();
    summary.Number(transferWidth);
    summary.Number(transferHeight);
    summary.Number(transferWarmup);
    summary.Number(transferSamples);
    summary.EndRow();
    if (!transferTimeline)
    {
        summary.BeginRow();
        summary.EndRow();
        headings(summary, {L"Image check scenario", L"SSAA", L"Mode", L"Check", L"Simulation step", L"Status",
            L"Visible", L"LOD0", L"LOD1", L"LOD2", L"LOD mismatches", L"Sort mismatches", L"RGB RMSE", L"RMSE limit"});
        for (const auto& check : transferImageChecks)
        {
            const auto& stage = transferCases[check.caseIndex];
            summary.BeginRow();
            summary.Text(perfScenarios[stage.scenario].name);
            summary.Number(stage.ssaa);
            summary.Text(ModeName(stage.path));
            summary.Text(stage.purpose == TransferCase::ImageReference ? L"Reference" :
                         stage.purpose == TransferCase::ImageRepeat ? L"Single repeat" :
                         stage.path == Path::MultiWindFieldCull ? L"Compared to MultiWindField" : L"Multi comparison");
            summary.Number(check.step);
            summary.Text(check.status);
            summary.Number(check.visible);
            for (const auto count : check.lodCounts)
                summary.Number(count);
            summary.Number(check.lodMismatches);
            summary.Number(check.sortMismatches);
            summary.Number(check.rmse);
            summary.Number(check.rmseLimit);
            summary.EndRow();
        }
    }
    GrassTransferWorkbook::Save(transferResultPath.c_str(), summary.Finish(false), frames.Finish(true),
                                comparison.Finish(true));
}
