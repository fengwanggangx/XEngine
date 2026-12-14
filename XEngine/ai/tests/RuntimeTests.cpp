#include "../CAIPythonRuntime.h"
#include <iostream>

int main(int argc, char** argv)
{
    if (argc != 3)
        return 1;
    std::promise<bool> completed;
    CAIPythonRuntime runtime;
    auto error = runtime.Start(argv[1], argv[2]);
    if (!error.empty())
    {
        std::cerr << error << std::endl;
        return 1;
    }
    auto result = completed.get_future();
    if (!runtime.PlanTurn("", "", "再看第 2 只", "600519", [&](std::string&& plan, bool success)
    {
        completed.set_value(success && plan.find("query_quote") != std::string::npos &&
            plan.find("#2") != std::string::npos && plan.find("600519") == std::string::npos);
    }))
        return 1;
    if (result.wait_for(std::chrono::seconds(5)) != std::future_status::ready || !result.get())
        return 1;
    runtime.Stop();
    return runtime.Submit([](auto*, auto){}) ? 1 : 0;
}
