#pragma once

#include <condition_variable>
#include <filesystem>
#include <functional>
#include <future>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>

struct _object;

class CAIPythonRuntime final
{
public:
	using _TyPlanHandler = std::function<void(std::string&&, bool)>;
	using _TyTask = std::function<void(_object*, std::stop_token)>;

	CAIPythonRuntime() = default;
	~CAIPythonRuntime();
	CAIPythonRuntime(const CAIPythonRuntime& arg) = delete;
	CAIPythonRuntime& operator=(const CAIPythonRuntime& arg) = delete;

	void Stop();
	bool Submit(_TyTask&& task);
	bool PlanTurn(const std::string& model, const std::string& key, const std::string& text, const std::string& previousCode, _TyPlanHandler&& handler);
	std::string Start(const std::filesystem::path& home, const std::filesystem::path& scripts);

private:
	void Run(std::stop_token stop, const std::filesystem::path& home, const std::filesystem::path& scripts, std::promise<std::string>& ready);

	std::mutex m_task_mutex;
	std::condition_variable_any m_task_ready;
	_TyTask m_task;
	bool m_accepting{ false };
	bool m_busy{ false };
	std::jthread m_worker;
};
