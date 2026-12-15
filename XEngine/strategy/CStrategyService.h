#ifndef XENGINE_STRATEGY_CSTRATEGYSERVICE_H
#define XENGINE_STRATEGY_CSTRATEGYSERVICE_H

#include "IStrategy.h"
#include "CStrategyExecutionManager.h"
#include "../trade/TradeTypes.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <map>
#include <unordered_set>
#include <variant>
#include <vector>

class CIndicator;
class CRequest;
class CHQService;
class CStrategyContext;
class CTradeService;
class CAccountService;
enum class SessionState;

enum class StrategyEventType
{
	Start,
	Pause,
	Stop,
	Quote,
	Depth,
	MarketTrade,
	Bar,
	Order,
	Trade,
	Timer,
	Action,
	History,
	MarketState
};

using _TyStrategyEventData = std::variant<std::monostate, _TyQuoteData, _TyDepthData, _TyMarketTradeData, _TyBarData, COrderEvent, CTradeEvent, CTimerEvent, std::vector<_TyBarData>, bool>;

// 封装策略控制、行情、交易及历史事件，支持排队分发和完成通知。
struct CStrategyEvent
{
	CStrategyEvent();
	StrategyEventType m_type{ StrategyEventType::Quote };
	std::uint64_t m_sequence{ 0 };
	_TyStrategyEventData m_data;
	std::shared_ptr<std::promise<bool>> m_completion;
	std::string m_action;
	std::string m_security;

	bool IsMarketEvent() const;
};

// 持有单只股票对应的策略对象和上下文，隔离该股票的业务状态。
struct CStrategyStockInstance
{
	CSecurity m_security;
	std::unique_ptr<CStrategyContext> m_context;
	std::unique_ptr<IStrategy> m_strategy;
};

// 保存一份策略配置的股票实例、生命周期、事件队列、活动订单及运行指标。
struct CStrategyRuntime
{
	std::uint64_t m_instance_id{ 0 };
	CStrategyConfig m_config;
	std::vector<CStrategyStockInstance> m_securities;
	std::atomic<StrategyState> m_state{ StrategyState::Created };
	std::atomic_bool m_accept_market_events{ false };
	std::atomic_bool m_removing{ false };

	std::mutex m_events_mutex;
	std::condition_variable m_idle_condition;
	std::deque<CStrategyEvent> m_events;
	bool m_scheduled{ false };
	bool m_executing_callback{ false };

	std::mutex m_orders_mutex;
	std::unordered_set<_TyOrderId> m_active_order_ids;

	std::mutex m_metrics_mutex;
	std::uint64_t m_last_event_sequence{ 0 };
	std::uint64_t m_dropped_market_events{ 0 };
	std::int64_t m_last_callback_duration_us{ 0 };
	std::int64_t m_max_callback_duration_us{ 0 };
	std::string m_last_error;
	std::string m_business_state;
	std::string m_details_json;
	std::map<std::string, std::pair<std::string, std::string>> m_security_details;
};

// 以策略 ID 和信号 ID 唯一标识策略信号。
struct CSignalKey
{
	_TyStrategyId m_id{ 0 };
	_TySignalId m_signal_id{ 0 };

	bool operator==(const CSignalKey& arg) const;
};

// 为策略信号组合键提供哈希计算。
struct CSignalKeyHash
{
	std::size_t operator()(const CSignalKey& key) const;
};

enum class SignalState
{
	Pending,
	Accepted,
	Rejected
};

// 管理策略加载与生命周期、按证券创建实例、串行调度事件，并路由行情和交易回报。
class CStrategyService final
{
	friend class CStrategyContext;
	friend class CServiceRoutingTests;
	friend class CBrokerServiceTests;
	using _TyStateHandler = std::function<void(const CStrategySnapshot&)>;

public:
	~CStrategyService();
	CStrategyService(const CStrategyService& arg) = delete;
	CStrategyService& operator=(const CStrategyService& arg) = delete;
	CStrategyService(CHQService* pHQService, CTradeService* pTradeService, CAccountService* pAccountService, CIndicator& indicator);

public:
	bool Initialize();
	using AccountScope = std::unordered_set<_TyAccount, CAccountHash>;
	bool OnRequest(const CRequest& req, const AccountScope& scope);
	bool RemoveStrategy(_TyStrategyId id);
	bool CreateStrategy(const CStrategyConfig& config);
	IStrategy* CreateStrategy(const std::string& strType) const;

	const std::string& GetLastError() const;

public:
	void StopAll();
	bool StopStrategy(_TyStrategyId id);
	bool StartStrategy(_TyStrategyId id);
	bool PauseStrategy(_TyStrategyId id);

public:
	bool IsMarketAvailable() const;
	std::vector<CStrategySnapshot> GetSnapshots() const;
	void RegisterStateHandler(_TyStateHandler&& handler);
	std::optional<CStrategySnapshot> GetSnapshot(_TyStrategyId id) const;

public:
	bool OnReply(const CRequest& req);
	void OnHQMarketState(SessionState state, const std::string& strReason);
	void OnReply(const CRequest& origin, const trade::CCounterReply& reply);

private:
	void OnOrderEvent(const COrderEvent& ev);
	void OnTradeEvent(const CTradeEvent& ev);
	void OnAccountReady(const _TyAccount& account);
	void OnTradeEvent(const trade::CCounterEvent& event);
	void EndAccountUse(const _TyAccount& account, _TyStrategyId strategyId);
	bool BeginAccountUse(const _TyAccount& account, _TyStrategyId strategyId);
	COrderSubmitResult SubmitTradingOrder(const COrderIntent& intent, const std::shared_ptr<CStrategyRuntime>& runtime);

private:
	bool LoadStrategy();
	bool ActionStrategy(const CRequest& req);
	bool RequestHistory(_TyStrategyId id, const CSecurity& security, std::int64_t begin);
	bool AddStrategy(const CRequest& req);
	bool ModifyStrategy(const CRequest& req);
	bool DeleteStrategy(const CRequest& req);
	bool ControlStrategy(const CRequest& req);
	void AddRoutes(const CStrategyConfig& cfg);
	bool QueryRuntime(const CRequest& req, const AccountScope& scope) const;
	void RemoveRoutes(const CStrategyConfig& cfg);
	bool QueryStrategies(const CRequest& req, const AccountScope& scope) const;
	static std::string GetMarketKey(const CRequest& req);
	static bool IsFinishedOrderStatus(OrderStatus status);
	bool CancelOrder(_TyStrategyId id, _TyOrderId orderId);
	bool ExecuteControl(_TyStrategyId id, StrategyEventType type);
	bool DispatchEvent(CStrategyRuntime& runtime, CStrategyEvent& ev);
	void DrainEvents(const std::shared_ptr<CStrategyRuntime>& runtime);
	void WaitUntilIdle(const std::shared_ptr<CStrategyRuntime>& runtime);
	std::shared_ptr<CStrategyRuntime> FindRuntime(_TyStrategyId id) const;
	void RouteMarketEvent(const std::string& strKey, CStrategyEvent&& ev);
	void NotifySnapshot(const std::shared_ptr<CStrategyRuntime>& runtime);
	COrderSubmitResult SubmitOrder(_TyStrategyId id, const COrderIntent& intent);
	void HandleStrategyException(CStrategyRuntime& runtime, const std::string& strError);
	CStrategySnapshot MakeSnapshot(const std::shared_ptr<CStrategyRuntime>& runtime) const;
	bool EnqueueEvent(const std::shared_ptr<CStrategyRuntime>& runtime, CStrategyEvent&& ev);

private:
	std::mutex m_account_users_mutex;
	std::unordered_map<_TyAccount, std::unordered_set<_TyStrategyId>, CAccountHash> m_running_strategies;
	std::mutex m_operations_mutex;
	CIndicator& m_indicator;
	CStrategyExecutionManager m_execution;
	CHQService* m_hq_service{ nullptr };
	// Borrowed from CBootLoader; trading callbacks are stopped before destruction.
	CTradeService* m_trade_service{ nullptr };
	CAccountService* m_account_service{ nullptr };

	mutable std::shared_mutex m_strategies_mutex;
	std::unordered_map<_TyStrategyId, std::shared_ptr<CStrategyRuntime>> m_runtimes;

	mutable std::shared_mutex m_routes_mutex;
	std::unordered_map<std::string, std::unordered_set<_TyStrategyId>> m_market_routes;

	mutable std::shared_mutex m_orders_mutex;
	using _TyOrderRouteIndex = std::pair<_TyAccount, _TyOrderId>;

	struct COrderRouteHash
	{
		std::size_t operator()(const _TyOrderRouteIndex& key) const noexcept;
	};

	std::unordered_map<_TyOrderRouteIndex, _TyStrategyId, COrderRouteHash> m_order_routes;
	std::unordered_map<_TyOrderRouteIndex, _TyStrategyId, COrderRouteHash> m_client_order_routes;

	std::mutex m_signals_mutex;
	std::unordered_map<CSignalKey, SignalState, CSignalKeyHash> m_signals;

	std::mutex m_handlers_mutex;
	std::vector<_TyStateHandler> m_state_handlers;

	std::atomic_uint64_t m_instance_id{ 1 };
	std::atomic_bool m_market_available{ false };
	std::atomic_bool m_stopping{ false };
	std::string m_last_error;
};

#endif
