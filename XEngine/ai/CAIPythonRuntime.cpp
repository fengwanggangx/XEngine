#include "CAIPythonRuntime.h"

#include <Python.h>
#include <exception>
#include <memory>
#include <utility>

namespace
{
	struct CPythonDeleter
	{
		void operator()(PyObject* pObject) const
		{
			Py_XDECREF(pObject);
		}
	};

	using _TyPythonObject = std::unique_ptr<PyObject, CPythonDeleter>;
} // namespace

CAIPythonRuntime::~CAIPythonRuntime()
{
	Stop();
}

std::string CAIPythonRuntime::Start(const std::filesystem::path& home, const std::filesystem::path& scripts)
{
	if (m_worker.joinable())
	{
		return "AI Python runtime already started";
	}

	std::promise<std::string> ready;
	std::future<std::string> result = ready.get_future();
	m_worker = std::jthread([this, home, scripts, ready = std::move(ready)](std::stop_token stop) mutable
	{
		Run(stop, home, scripts, ready);
	});
	std::string error = result.get();
	if (!error.empty())
	{
		m_worker.join();
	}
	return error;
}

bool CAIPythonRuntime::Submit(_TyTask&& task)
{
	{
		std::lock_guard<std::mutex> lock(m_task_mutex);
		if (!task || !m_accepting || m_busy)
		{
			return false;
		}
		m_busy = true;
		m_task = std::move(task);
	}
	m_task_ready.notify_one();
	return true;
}

bool CAIPythonRuntime::PlanTurn(const std::string& model, const std::string& key, const std::string& text, const std::string& previousCode, _TyPlanHandler&& handler)
{
	return Submit([model, key, text, previousCode, handler = std::move(handler)](PyObject* pAgent, std::stop_token stop)
	{
		if (stop.stop_requested())
		{
			return;
		}
		_TyPythonObject function(PyObject_GetAttrString(pAgent, "plan_turn"));
		_TyPythonObject result(function ? PyObject_CallFunction(function.get(), "ssss", model.c_str(), key.c_str(), text.c_str(), previousCode.c_str()) : nullptr);
		Py_ssize_t size = 0;
		const char* pSecurity = result ? PyUnicode_AsUTF8AndSize(result.get(), &size) : nullptr;
		if (!stop.stop_requested())
		{
			handler((nullptr != pSecurity) && (4096 >= size) ? std::string(pSecurity, size) : std::string(), nullptr != pSecurity);
		}
	});
}

void CAIPythonRuntime::Stop()
{
	{
		std::lock_guard<std::mutex> lock(m_task_mutex);
		m_accepting = false;
	}
	if (m_worker.joinable())
	{
		m_worker.request_stop();
		m_worker.join();
	}
}

void CAIPythonRuntime::Run(std::stop_token stop, const std::filesystem::path& home, const std::filesystem::path& scripts, std::promise<std::string>& ready)
{
	if (0 != Py_IsInitialized())
	{
		ready.set_value("CPython is already initialized");
		return;
	}

	PyConfig config;
	PyConfig_InitIsolatedConfig(&config);
	config.write_bytecode = 0;
	PyStatus status = PyConfig_SetString(&config, &config.home, home.wstring().c_str());
	if (0 == PyStatus_Exception(status))
	{
		status = Py_InitializeFromConfig(&config);
	}
	std::string error;
	if (0 != PyStatus_Exception(status))
	{
		error = nullptr != status.err_msg ? status.err_msg : "CPython initialization failed";
	}
	PyConfig_Clear(&config);
	if (!error.empty())
	{
		ready.set_value(std::move(error));
		return;
	}

	{
		_TyPythonObject path(PyUnicode_FromWideChar(scripts.wstring().c_str(), -1));
		_TyPythonObject agent;
		if (path && 0 == PyList_Insert(PySys_GetObject("path"), 0, path.get()))
		{
			agent.reset(PyImport_ImportModule("agent"));
		}
		if (!agent)
		{
			PyErr_Clear();
			ready.set_value("Failed to import AI agent");
		}
		else
		{
			{
				std::lock_guard<std::mutex> lock(m_task_mutex);
				m_accepting = true;
			}
			ready.set_value({});
			for (;;)
			{
				_TyTask task;
				PyThreadState* pState = PyEval_SaveThread();
				{
					std::unique_lock<std::mutex> lock(m_task_mutex);
					m_task_ready.wait(lock, stop, [this]()
					{
						return static_cast<bool>(m_task);
					});
					task = std::move(m_task);
				}
				PyEval_RestoreThread(pState);
				if (!task)
				{
					break;
				}
				try
				{
					task(agent.get(), stop);
				}
				catch (const std::exception&)
				{
					PyErr_Clear();
				}
				PyErr_Clear();
				{
					std::lock_guard<std::mutex> lock(m_task_mutex);
					m_busy = false;
				}
			}
		}
	}
	Py_FinalizeEx();
}
