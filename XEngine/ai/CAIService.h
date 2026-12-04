#pragma once

#include "../request/request.h"
#include "../strategy/CTradeService.h"

#include <memory>

class CHQService;

class CAIService final
{
public:
	using _TyPlanHandler = std::function<void(std::string&&, bool)>;
	using _TyPlanner = std::function<bool(const std::string&, const std::string&, _TyPlanHandler&&)>;

	using _TyPositionBook = CTradeService::CPositionBook;
	using _TyPositionReader = std::function<std::optional<_TyPositionBook>(net::_TyConnectionId, const _TyAccount&)>;

	explicit CAIService(CHQService& market, _TyPlanner&& planner = {}, _TyPositionReader&& positionReader = {});
	void Disconnect(net::_TyConnectionId id);
	void OnRequest(const CRequest& req);

private:
	struct CState;
	struct CTurn;
	std::shared_ptr<CState> m_state;
	CHQService& m_market;
	_TyPlanner m_planner;
	_TyPositionReader m_position_reader;
};
