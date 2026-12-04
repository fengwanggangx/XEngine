#ifndef XENGINE_SYSTEM_CENGINECENTER_H
#define XENGINE_SYSTEM_CENGINECENTER_H

#include "../network/common_net.h"
#include "../request/request.h"
#include "../strategy/CTradeService.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <unordered_map>

class CSession;
class CHQService;
class CAIService;

class CStrategyService;
class CAccountService;
enum class SessionState;

namespace net
{
	class CTcpServer;
}

class CEngineCenter final
{
	friend class CServiceRoutingTests;

public:
	~CEngineCenter();
	CEngineCenter(const CEngineCenter& arg) = delete;
	CEngineCenter& operator=(const CEngineCenter& arg) = delete;
	CEngineCenter(net::CTcpServer* pTcpServer, CSession* pHQSession, CSession* pBrokerSession, CHQService* pHQService, CStrategyService* pStrategyService, CTradeService* pTradeService, CAccountService* pAccountService);

	bool Initialize();
	void EnableAI();
	std::string EnableAIModel(const std::filesystem::path& home, const std::filesystem::path& scripts, const std::string& model, const std::string& key);
	void OnRequest(const CRequest& req);

	bool OnBrokerReply(const CRequest& req);
	bool OnHQMarketReply(const CRequest& req);
	void OnBrokerStateChanged(SessionState state, const std::string& strReason);
	void OnHQMarketStateChanged(SessionState state, const std::string& strReason);

private:
	int OnClientNetEvent(const net::CNetEvent& ev);
	bool BroadcastTrade(const CRequest& push);

	bool HandleAuth(net::_TyConnectionId id, const CRequest& req);
	bool HandleHeartbeat(net::_TyConnectionId id, const CRequest& req);
	bool HandleRegisterAuth(net::_TyConnectionId id, const CRequest& req);
	bool HandleTradeRequest(net::_TyConnectionId id, const CRequest& req);
	bool HandleStrategyRequest(net::_TyConnectionId id, const CRequest& req);
	bool HandleTradeAccountRequest(net::_TyConnectionId id, const CRequest& req, const std::string& strUser);
	bool HandleWatchlistRequest(const CRequest& req, const std::string& strUser);
	std::optional<CTradeService::CPositionBook> ReadAIPositions(net::_TyConnectionId id, const _TyAccount& account) const;
	bool IsOwnedAccount(const std::string& strUser, const _TyAccount& account) const;

	bool HandleReAuth(const CRequest& req);
	int HandleClientDisconnected(net::_TyConnectionId id);

private:
	bool Login(const CRequest& req, std::string& strToken);
	std::pair<bool, std::string> IsAuthenticated(net::_TyConnectionId id) const;
	void SendResponse(const CRequest& req, int nErrorCode, const std::string& strMessage) const;

private:
	mutable std::mutex m_state_mutex;
	std::unordered_map<net::_TyConnectionId, std::string> m_auth_clients;
	std::unordered_map<std::string, std::chrono::steady_clock::time_point> m_client_tokens;

	std::unordered_map<std::string, std::string> m_token_users;

private:
	// Borrowed from CBootLoader; callback producers stop before service destruction.
	net::CTcpServer* m_tcp_server{ nullptr };
	CSession* m_hq_session{ nullptr };
	CSession* m_broker_session{ nullptr };
	CHQService* m_hq_service{ nullptr };
	CStrategyService* m_strategy_service{ nullptr };
	CTradeService* m_trade_service{ nullptr };
	CAccountService* m_account_service{ nullptr };
	std::unique_ptr<CAIService> m_ai_service;
};

#endif
