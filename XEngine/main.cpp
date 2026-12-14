#include "log/CLogger.h"
#include "./network/CHttpServer.h"
#include "./network/CTcpServer.h"
#include "./network/common_net.h"
#include "./system/CBootLoader.h"
#ifdef __linux__
#include <cerrno>
#include <pthread.h>
#include <signal.h>
#endif
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>

std::unique_ptr<net::CHttpResponseData> MakeResponse(int nStatus, std::string strBody, const std::string& strContentType = "text/plain; charset=utf-8")
{
	std::unique_ptr<net::CHttpResponseData> response = std::make_unique<net::CHttpResponseData>();
	response->m_status = nStatus;
	response->m_headers["Content-Type"] = strContentType;
	response->m_body = std::move(strBody);
	return response;
}

void HttpTest(net::CHttpServer* pHttpServer)
{
	if (nullptr == pHttpServer)
	{
		return;
	}

	// GET http://server-ip:8080/health
	pHttpServer->RegisterHandler(net::HttpMethod::GET, "/health", [](const net::CHttpRequest&)
	{
		return MakeResponse(200, R"({"status":"ok"})", "application/json; charset=utf-8");
	});

	// GET http://server-ip:8080/hello?name=XEngine
	pHttpServer->RegisterHandler(net::HttpMethod::GET, "/hello", [](const net::CHttpRequest& request)
	{
		std::string strName = request.GetQuery("name");
		if (strName.empty())
		{
			strName = "world";
		}
		return MakeResponse(200, "hello, " + strName + "\n");
	});

	// POST http://server-ip:8080/echo
	pHttpServer->RegisterHandler(net::HttpMethod::POST, "/echo", [](const net::CHttpRequest& request)
	{
		const std::string strContentType = request.GetHeader("content-type");
		return MakeResponse(200, request.GetBody(),
			strContentType.empty() ? "application/octet-stream" : strContentType);
	});
}

int main()
{
#ifdef __linux__
	// Workers inherit the mask. Never call libevent or the logger from a signal handler.
	sigset_t shutdownSignals;
	sigemptyset(&shutdownSignals);
	sigaddset(&shutdownSignals, SIGTERM);
	sigaddset(&shutdownSignals, SIGINT);
	if (pthread_sigmask(SIG_BLOCK, &shutdownSignals, nullptr) != 0)
	{
		std::cerr << "Cannot block shutdown signals\n";
		return 19;
	}
#endif
	CLogger::Initialize("xengine");
	CLogger::Write(Level::Info, "startup", "Service starting");
	CBootLoader boot;
	if (!boot.Initialize())
	{
		CLogger::Write(Level::Error, "startup", boot.GetLastError());
		return boot.GetErrorCode();
	}
	HttpTest(&boot.GetHttpServer());
#ifdef __linux__
	std::jthread shutdown([&](std::stop_token stop)
	{
		const timespec timeout{ 0, 200000000 };
		while (!stop.stop_requested())
		{
			const int received = sigtimedwait(&shutdownSignals, nullptr, &timeout);
			if (received < 0 && (errno == EAGAIN || errno == EINTR))
				continue;
			if (received < 0)
				CLogger::Write(Level::Error, "shutdown", "Signal wait failed");
			else
				CLogger::Write(Level::Info, "shutdown", "Shutdown requested by signal ", received);
			// Run joins the TCP loop before Finalize drains outstanding callbacks.
			boot.GetHttpServer().ShutDown();
			return;
		}
	});
#endif
	const bool success = boot.Run();
#ifdef __linux__
	shutdown.request_stop();
	shutdown.join();
#endif
	if (!success)
	{
		CLogger::Write(Level::Error, "startup", boot.GetLastError());
		return boot.GetErrorCode();
	}
	boot.Finalize();
	CLogger::Write(Level::Info, "startup", "Service stopped");
	return 0;
}
