#include "HybridGrassApp.h"
#include <cstring>
#include <exception>
#include <fstream>
using namespace Common;

int WINAPI WinMain(const HINSTANCE hInstance, HINSTANCE prevInstance,
                   PSTR cmdLine, int showCmd)
{
    const bool transferCommand = cmdLine && strstr(cmdLine, "--perf-grass-transfer") != nullptr;
    // Enable run-time memory check for debug builds.
#if defined(DEBUG) || defined(_DEBUG)
    _CrtSetDbgFlag(_CRTDBG_ALLOC_MEM_DF | _CRTDBG_LEAK_CHECK_DF);
#endif

    try
    {
        HybridGrassApp theApp(hInstance);
#if !defined(DEBUG) && !defined(_DEBUG)
        if (transferCommand)
        {
            theApp.EnableGrassTransferBenchmark(
                strstr(cmdLine, "--perf-grass-transfer-smoke") != nullptr,
                strstr(cmdLine, "--perf-grass-transfer-timeline") != nullptr);
        }
        else if (cmdLine && strstr(cmdLine, "--perf-sweep") != nullptr)
        {
            theApp.EnablePerformanceSweepMode(4, 12);
        }
        else if (cmdLine && strstr(cmdLine, "--perf-test") != nullptr)
        {
            theApp.EnablePerformanceTestMode(5, 20);
        }
        else
        {
            theApp.EnablePerformanceSweepMode(4, 12);
        }
#endif
        
        if (!theApp.Initialize())
            return transferCommand ? 1 : 0;

        auto result = theApp.Run();
        return result;
    }
    catch (DxException& e)
    {
        if (transferCommand)
        {
            std::wofstream error("grass-transfer-error.txt");
            error << e.ToString() << L'\n';
            return 1;
        }
        MessageBox(nullptr, e.ToString().c_str(), L"HR Failed", MB_OK);
        return 0;
    }
    catch (const std::exception& e)
    {
        if (transferCommand)
        {
            std::ofstream error("grass-transfer-error.txt");
            error << e.what() << '\n';
            return 1;
        }
        MessageBoxA(nullptr, e.what(), "Error", MB_OK);
        return 0;
    }
}
