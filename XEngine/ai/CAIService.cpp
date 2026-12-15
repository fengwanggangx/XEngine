#include "CAIService.h"

#include "../network/CNetTools.h"
#include "../request/request.pb.h"
#include "../system/CHQService.h"
#include "../strategy/StrategySettings.h"

#include <rapidjson/document.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <regex>
#include <unordered_map>
#include <utility>

namespace
{
	using _TyChatResponse = request::ai::ChatResponse;

	void Reply(const CRequest& req, const _TyChatResponse& reply)
	{
		CRequest response;
		response.SetType(_TyRequest::AI_CHAT);
		response.SetId(req.GetId());
		response.SetData(reply);
		net::SendRequest(req.GetConnectionId(), response);
	}

	_TyChatResponse MakeReply(const CRequest& req, const std::string& conversation, _TyChatResponse::Status status, const std::string& message)
	{
		_TyChatResponse result;
		result.set_request_id(std::to_string(req.GetId()));
		result.set_conversation_id(conversation);
		result.set_status(status);
		result.set_reply(message);
		return result;
	}

	bool ReadDraftParameters(const rapidjson::Value& args, strategy::_TyParameters& parameters, std::string& error)
	{
		parameters = { { "buy_mode", "quantity" }, { "sell_mode", "all" }, { "ma_type", "sma" }, { "auto_rearm", "0" } };
		for (const auto& field : args.GetObject())
		{
			std::string key(field.name.GetString(), field.name.GetStringLength());
			if ("security" == key)
			{
				continue;
			}
			if (("short_window" == key || "long_window" == key || "buy_value" == key || "sell_value" == key) && field.value.IsInt64() && 0 < field.value.GetInt64())
			{
				parameters[key] = std::to_string(field.value.GetInt64());
				if ("sell_value" == key)
				{
					parameters["sell_mode"] = "quantity";
				}
			}
			else if (("bar_period" == key || "ma_type" == key) && field.value.IsString())
			{
				parameters[key].assign(field.value.GetString(), field.value.GetStringLength());
			}
			else
			{
				error = "草稿包含不支持或无效的策略参数";
				return false;
			}
		}

		for (const char* pField : { "short_window", "long_window", "bar_period", "buy_value" })
		{
			if (!parameters.contains(pField))
			{
				error = "请同时提供短期均线、长期均线、K 线周期和买入股数";
				return false;
			}
		}
		strategy::CSettings settings;
		return strategy::CSettings::Read("dual_ma_cross", parameters, settings, error);
	}

	CSecurity ParseSecurity(const std::string& text)
	{
		static const std::regex pattern(R"((?:^|[^0-9])([036][0-9]{5})(?=$|[^0-9]))");
		std::smatch match;
		if (!std::regex_search(text, match, pattern))
		{
			return {};
		}
		std::string code = match[1].str();
		std::smatch second;
		if (std::regex_search(match[0].second, text.cend(), second, pattern) ||
			((text != code) && (std::string::npos == text.find("行情")) &&
				(std::string::npos == text.find("报价")) && (std::string::npos == text.find("现价"))))
		{
			return {};
		}
		return CSecurity(code, '6' == code.front() ? Exchange::sse : Exchange::szse);
	}
	bool ReadExitOrBreakout(const std::string& type, const rapidjson::Value& args,
		strategy::_TyParameters& parameters, std::string& error)
	{
		error = "请明确触发条件、买卖方向和股数，卖出全部请注明全部。";
		parameters["auto_rearm"] = "0";
		bool all = false;
		for (const auto& field : args.GetObject())
		{
			std::string key(field.name.GetString(), field.name.GetStringLength());
			if (key == "security")
			{
				continue;
			}
			if (key == "sell_all" && field.value.IsBool())
			{
				all = field.value.GetBool();
				continue;
			}
			if (key == "buy_value" || key == "sell_value")
			{
				if (!field.value.IsInt64() || field.value.GetInt64() <= 0)
				{
					return false;
				}
				parameters[key] = std::to_string(field.value.GetInt64());
				continue;
			}
			if (!field.value.IsString() || key == "auto_rearm" || key == "buy_mode" ||
				key == "sell_mode" || key.ends_with("_enabled") || key.find('|') != std::string::npos)
			{
				return false;
			}
			parameters[key].assign(field.value.GetString(), field.value.GetStringLength());
		}
		if (type == "price_breakout" && (!parameters.contains("direction") || !parameters.contains("action")))
		{
			return false;
		}
		if (strategy::Value(parameters, "action") == "buy")
		{
			if (!parameters.contains("buy_value") || parameters.contains("sell_value") || args.HasMember("sell_all"))
			{
				return false;
			}
			parameters["buy_mode"] = "quantity";
		}
		else
		{
			if (parameters.contains("buy_value") || all == parameters.contains("sell_value"))
			{
				return false;
			}
			parameters["sell_mode"] = all ? "all" : "quantity";
		}
		if (type == "take_profit_stop_loss")
		{
			for (const std::string prefix : { "take_profit", "stop_loss" })
			{
				bool enabled = parameters.contains(prefix + "_value");
				if (enabled != parameters.contains(prefix + "_mode"))
				{
					return false;
				}
				parameters[prefix + "_enabled"] = enabled ? "1" : "0";
			}
		}
		if (type == "trailing_take_profit" && (!parameters.contains("activation_mode") || !parameters.contains("drawdown_mode")))
		{
			return false;
		}
		strategy::CSettings settings;
		return strategy::CSettings::Read(type, parameters, settings, error);
	}

	CSecurity ParsePositionSecurity(const std::string& symbol)
	{
		std::size_t separator = symbol.rfind('.');
		if (std::string::npos == separator)
		{
			CSecurity security = ParseSecurity(symbol);
			return security.IsValid() ? security : CSecurity(symbol, Exchange::unknown);
		}
		return CSecurity(symbol.substr(0, separator), ParseMarket(symbol.substr(separator + 1)));
	}

	struct CPositionMark
	{
		CSecurity m_security;
		std::int64_t m_quantity{ 0 };
		std::int64_t m_cost{ 0 };
		bool m_cost_known{ false };
		std::optional<double> m_marked_value;
		std::int64_t m_quote_time{ 0 };
	};

	struct CPositionMarks
	{
		std::mutex m_mutex;
		std::vector<CPositionMark> m_rows;
		std::size_t m_remaining{ 0 };
		std::uint64_t m_version{ 0 };
		std::uint64_t m_epoch{ 0 };
		std::int64_t m_time{ 0 };
	};
} // namespace

struct CAIService::CState
{
	struct CConversation
	{
		std::string m_id;
		_TyRequestId m_pending{ 0 };
		std::string m_previous_code;
		request::ai::Result m_screen;
		std::optional<request::ai::ScreeningCriteria> m_pending_screen;
	};

	std::mutex m_mutex;
	std::unordered_map<net::_TyConnectionId, CConversation> m_conversations;
};

struct CAIService::CTurn
{
	using _TySecurityHandler = std::function<void(const CSecurity&)>;
	std::weak_ptr<CState> m_state;
	CRequest m_request;
	std::string m_conversation;

	bool IsPending() const
	{
		std::shared_ptr<CState> state = m_state.lock();
		if (!state)
		{
			return false;
		}
		std::lock_guard<std::mutex> lock(state->m_mutex);
		const auto mIter = state->m_conversations.find(m_request.GetConnectionId());
		return (state->m_conversations.end() != mIter) && (m_conversation == mIter->second.m_id) &&
			   (m_request.GetId() == mIter->second.m_pending);
	}

	void Finish(_TyChatResponse&& reply) const
	{
		std::shared_ptr<CState> state = m_state.lock();
		if (!state)
		{
			return;
		}
		{
			std::lock_guard<std::mutex> lock(state->m_mutex);
			const auto mIter = state->m_conversations.find(m_request.GetConnectionId());
			if ((state->m_conversations.end() == mIter) || (m_conversation != mIter->second.m_id) ||
				(m_request.GetId() != mIter->second.m_pending))
			{
				return;
			}
			mIter->second.m_pending = 0;
			if (reply.result().has_stock_list())
			{
				mIter->second.m_screen = reply.result();
				mIter->second.m_pending_screen.reset();
			}
			if (reply.result().has_quote_detail())
			{
				mIter->second.m_previous_code = reply.result().quote_detail().quote().security().code();
			}
			else if (reply.result().has_strategy_draft())
			{
				mIter->second.m_previous_code = reply.result().strategy_draft().security().code();
			}
		}
		Reply(m_request, reply);
	}

	void Finish(_TyChatResponse::Status status, const std::string& message) const
	{
		Finish(MakeReply(m_request, m_conversation, status, message));
	}

	void Resolve(CHQService& market, const std::string& security, _TySecurityHandler&& handler) const
	{
		if (!IsPending())
		{
			return;
		}
		CSecurity code = ParseSecurity(security);
		if (code.IsValid())
		{
			handler(code);
			return;
		}
		market.QuerySecurities([turn = *this, security, handler = std::move(handler)](const CRequest& reply)
		{
			if (!turn.IsPending())
			{
				return;
			}
			if (!reply.GetData().has_security_list())
			{
				turn.Finish(_TyChatResponse::FAILED, "证券列表暂不可用，请输入证券代码");
				return;
			}
			CSecurity resolved;
			for (const auto& info : reply.GetData().security_list().securities())
			{
				if (security != info.name())
				{
					continue;
				}
				Exchange exchange = static_cast<Exchange>(info.security().exchange());
				if ((Exchange::sse != exchange) && (Exchange::szse != exchange))
				{
					continue;
				}
				CSecurity match(info.security().symbol(), exchange);
				if (resolved.IsValid() && !(resolved == match))
				{
					turn.Finish(_TyChatResponse::COMPLETE, "有多个同名证券，请输入证券代码");
					return;
				}
				resolved = match;
				resolved.m_name = info.name();
			}
			if (!resolved.IsValid())
			{
				turn.Finish(_TyChatResponse::COMPLETE, "未找到这个证券名称，请输入证券代码");
				return;
			}
			handler(resolved);
		});
	}

	void Draft(const CSecurity& security, const std::string& type, const strategy::_TyParameters& parameters) const
	{
		_TyChatResponse response = MakeReply(m_request, m_conversation, _TyChatResponse::COMPLETE,
			"已生成未启用的策略草稿，请核对证券、触发条件和交易数量。");
		request::ai::Result* pResult = response.mutable_result();
		pResult->set_result_id(std::to_string(m_request.GetId()));
		request::ai::StrategyDraft* pDraft = pResult->mutable_strategy_draft();
		pDraft->set_strategy_type(type);
		pDraft->mutable_security()->set_code(security.m_code);
		pDraft->mutable_security()->set_exchange(GetMarketString(security.m_market));
		pDraft->mutable_security()->set_name(security.m_name);
		pDraft->mutable_parameters()->insert(parameters.begin(), parameters.end());
		Finish(std::move(response));
	}

	request::ai::StockList CurrentScreen() const
	{
		std::shared_ptr<CState> state = m_state.lock();
		if (state)
		{
			std::lock_guard<std::mutex> lock(state->m_mutex);
			const auto mIter = state->m_conversations.find(m_request.GetConnectionId());
			if ((state->m_conversations.end() != mIter) && (m_conversation == mIter->second.m_id) &&
				(m_request.GetId() == mIter->second.m_pending) &&
				(m_request.GetData().ai_chat_request().result_id() == mIter->second.m_screen.result_id()))
			{
				return mIter->second.m_screen.stock_list();
			}
		}
		return {};
	}

	request::ai::ScreeningCriteria GetScreenCriteria() const
	{
		std::shared_ptr<CState> state = m_state.lock();
		if (state)
		{
			std::lock_guard<std::mutex> lock(state->m_mutex);
			const auto mIter = state->m_conversations.find(m_request.GetConnectionId());
			if ((state->m_conversations.end() != mIter) && (m_conversation == mIter->second.m_id) &&
				(m_request.GetId() == mIter->second.m_pending) && mIter->second.m_pending_screen)
			{
				return *mIter->second.m_pending_screen;
			}
		}
		return CurrentScreen().criteria();
	}

	void RetainScreenCriteria(const request::ai::ScreeningCriteria& criteria) const
	{
		std::shared_ptr<CState> state = m_state.lock();
		if (state)
		{
			std::lock_guard<std::mutex> lock(state->m_mutex);
			const auto mIter = state->m_conversations.find(m_request.GetConnectionId());
			if ((state->m_conversations.end() != mIter) && (m_conversation == mIter->second.m_id) &&
				(m_request.GetId() == mIter->second.m_pending))
			{
				mIter->second.m_pending_screen = criteria;
			}
		}
	}

	void Screen(CHQService& market, const rapidjson::Value& args) const
	{
		if (!IsPending())
		{
			return;
		}

		request::ai::ScreeningCriteria criteria = GetScreenCriteria();
		for (const auto& field : args.GetObject())
		{
			std::string key(field.name.GetString(), field.name.GetStringLength());
			if (("breakout_days" == key) && field.value.IsUint() &&
				(1 <= field.value.GetUint()) && (60 >= field.value.GetUint()))
			{
				criteria.set_breakout_days(field.value.GetUint());
			}
			else if (("minimum_volume_ratio" == key) && field.value.IsNumber() &&
					 std::isfinite(field.value.GetDouble()) && (0 < field.value.GetDouble()))
			{
				criteria.set_minimum_volume_ratio(field.value.GetDouble());
			}
			else if (("exclude_st" == key) && field.value.IsBool())
			{
				criteria.set_exclude_st(field.value.GetBool());
			}
			else if (("sort_by_volume_ratio" == key) && field.value.IsBool())
			{
				criteria.set_sort_by_volume_ratio(field.value.GetBool());
			}
			else if (("needs_volume_threshold" != key) || !field.value.IsBool())
			{
				Finish(_TyChatResponse::COMPLETE, "请提供 1 到 60 个交易日的突破周期和有效的放量阈值。");
				return;
			}
		}
		if (args.HasMember("needs_volume_threshold") && args["needs_volume_threshold"].GetBool() && !criteria.has_minimum_volume_ratio())
		{
			RetainScreenCriteria(criteria);
			Finish(_TyChatResponse::COMPLETE, "累计成交量至少达到过去 5 个交易日日均量的多少倍？");
			return;
		}
		if (0 == criteria.breakout_days())
		{
			RetainScreenCriteria(criteria);
			Finish(_TyChatResponse::COMPLETE, "请指定突破周期，例如 20 个已完成交易日。");
			return;
		}

		CRequest request;
		request.SetExtraData("breakout_days", std::to_string(criteria.breakout_days()));
		if (criteria.has_minimum_volume_ratio())
		{
			request.SetExtraData("minimum_volume_ratio", std::to_string(criteria.minimum_volume_ratio()));
		}
		request.SetExtraData("exclude_st", criteria.exclude_st() ? "1" : "0");
		request.SetExtraData("sort_by_volume_ratio", criteria.sort_by_volume_ratio() ? "1" : "0");
		market.QueryStockScreen(std::move(request), [turn = *this, criteria](const CRequest& reply)
		{
			CRequest::_TyExtraRows rows;
			std::uint32_t missing = 0;
			std::uint32_t universe = 0;
			std::uint32_t matched = 0;
			std::int64_t time = 0;
			if (reply.GetErrorInfo() || !reply.GetExtraData("screen_rows", rows) ||
				!utility::to_number(reply.GetExtraData("data_time_ms"), time) ||
				!utility::to_number(reply.GetExtraData("missing_data_count"), missing) ||
				!utility::to_number(reply.GetExtraData("universe_count"), universe) ||
				!utility::to_number(reply.GetExtraData("match_count"), matched))
			{
				turn.Finish(_TyChatResponse::FAILED, "选股数据暂不可用，请检查行情服务和当日快照。");
				return;
			}
			_TyChatResponse response = MakeReply(turn.m_request, turn.m_conversation, _TyChatResponse::COMPLETE,
				0 == universe || missing == universe ? "缺少可用于筛选的行情或日线数据。" : (0 == matched ? "在有完整数据的股票中没有命中。" : "筛选完成，请在右侧查看条件、覆盖率和结果。"));
			request::ai::Result* pResult = response.mutable_result();
			pResult->set_result_id(std::to_string(turn.m_request.GetId()));
			pResult->set_data_time_ms(time);
			request::ai::StockList* pList = pResult->mutable_stock_list();
			pList->mutable_criteria()->CopyFrom(criteria);
			pList->set_missing_data_count(missing);
			pList->set_universe_count(universe);
			pList->set_match_count(matched);
			for (const auto& row : rows)
			{
				const auto code = row.find("code");
				const auto exchange = row.find("exchange");
				if (row.end() == code || row.end() == exchange)
				{
					continue;
				}
				request::ai::StockRow* pRow = pList->add_rows();
				pRow->mutable_security()->set_code(code->second);
				pRow->mutable_security()->set_exchange(exchange->second);
				const auto name = row.find("name");
				if (row.end() != name)
				{
					pRow->mutable_security()->set_name(name->second);
				}
				double value = 0;
				const auto change = row.find("change_percent");
				if (row.end() != change && utility::to_number(change->second, value) && std::isfinite(value))
				{
					pRow->set_change_percent(value);
				}
				const auto ratio = row.find("volume_ratio");
				if (row.end() != ratio && utility::to_number(ratio->second, value) && std::isfinite(value))
				{
					pRow->set_volume_ratio(value);
				}
			}
			turn.Finish(std::move(response));
		});
	}

	void FinishPositions(const _TyPositionReader& reader, const _TyAccount& account, CPositionMarks& marks) const
	{
		if (!IsPending())
		{
			return;
		}
		std::optional<_TyPositionBook> fresh = reader(m_request.GetConnectionId(), account);
		if (!fresh || (fresh->m_epoch != marks.m_epoch) || (fresh->m_version != marks.m_version))
		{
			Finish(_TyChatResponse::FAILED, "持仓快照在查询期间发生变化，请重试。");
			return;
		}

		std::stable_sort(marks.m_rows.begin(), marks.m_rows.end(), [](const CPositionMark& left, const CPositionMark& right)
		{
			return left.m_marked_value.value_or(-1) > right.m_marked_value.value_or(-1);
		});
		double value = 0;
		double profit = 0;
		std::uint32_t unpriced = 0;
		bool completeCost = true;
		std::int64_t oldestQuote = 0;
		for (const auto& row : marks.m_rows)
		{
			if (!row.m_marked_value)
			{
				++unpriced;
				continue;
			}
			value += *row.m_marked_value;
			if (row.m_cost_known)
			{
				profit += *row.m_marked_value - static_cast<double>(row.m_cost) / 100.0;
			}
			else
			{
				completeCost = false;
			}
			oldestQuote = 0 == oldestQuote ? row.m_quote_time : (std::min)(oldestQuote, row.m_quote_time);
		}

		_TyChatResponse response = MakeReply(m_request, m_conversation, _TyChatResponse::COMPLETE,
			marks.m_rows.empty() ? "该账户当前没有持仓。" : (0 == unpriced ? "持仓已按市值排序，请在右侧查看。" : "部分持仓缺少可用报价，右侧已标注。"));
		request::ai::Result* pResult = response.mutable_result();
		pResult->set_result_id(std::to_string(m_request.GetId()));
		pResult->set_data_time_ms(marks.m_time);
		request::ai::PositionSummary* pSummary = pResult->mutable_position_summary();
		pSummary->set_account_label(4 < account.second.size() ? "****" + account.second.substr(account.second.size() - 4) : "****");
		pSummary->set_unpriced_count(unpriced);
		pSummary->set_oldest_quote_time_ms(oldestQuote);
		if (0 == unpriced)
		{
			pSummary->set_market_value(value);
			if (completeCost)
			{
				pSummary->set_profit_loss(profit);
			}
		}
		for (const auto& row : marks.m_rows)
		{
			request::ai::PositionRow* pRow = pSummary->add_rows();
			pRow->mutable_security()->set_code(row.m_security.m_code);
			pRow->mutable_security()->set_exchange(GetMarketString(row.m_security.m_market));
			pRow->set_quantity(row.m_quantity);
			if (row.m_marked_value)
			{
				pRow->set_market_value(*row.m_marked_value);
				if (row.m_cost_known)
				{
					pRow->set_profit_loss(*row.m_marked_value - static_cast<double>(row.m_cost) / 100.0);
				}
				if ((0 == unpriced) && (0 < value))
				{
					pRow->set_weight_percent(*row.m_marked_value / value * 100);
				}
			}
		}
		Finish(std::move(response));
	}

	void Positions(CHQService& market, const _TyPositionReader& reader) const
	{
		if (!IsPending())
		{
			return;
		}
		_TyAccount account;
		if (!FmtAccount(m_request, account) || 64 < account.second.size())
		{
			Finish(_TyChatResponse::COMPLETE, "请先在对话上方选择一个已连接的交易账户。");
			return;
		}
		std::optional<_TyPositionBook> book = reader ? reader(m_request.GetConnectionId(), account) : std::nullopt;
		if (!book)
		{
			Finish(_TyChatResponse::FAILED, "所选账户不可访问或持仓尚未同步。");
			return;
		}

		std::shared_ptr<CPositionMarks> marks = std::make_shared<CPositionMarks>();
		marks->m_version = book->m_version;
		marks->m_epoch = book->m_epoch;
		marks->m_time = book->m_time;
		std::vector<std::size_t> queries;
		for (const auto& position : book->m_positions)
		{
			if (0 >= position.m_total)
			{
				continue;
			}
			CPositionMark& row = marks->m_rows.emplace_back();
			row.m_security = ParsePositionSecurity(position.m_security);
			row.m_quantity = position.m_total;
			row.m_cost = position.m_cost;
			row.m_cost_known = position.m_cost_known && 0 <= position.m_cost;
			Exchange exchange = row.m_security.m_market;
			if ((100 > queries.size()) && row.m_security.IsValid() &&
				((Exchange::sse == exchange) || (Exchange::szse == exchange) || (Exchange::bse == exchange)))
			{
				queries.push_back(marks->m_rows.size() - 1);
			}
		}
		marks->m_remaining = queries.size();
		if (queries.empty())
		{
			FinishPositions(reader, account, *marks);
			return;
		}

		for (std::size_t index : queries)
		{
			market.QueryQuote(marks->m_rows[index].m_security, [turn = *this, account, reader, marks, index](const CRequest& reply)
			{
				bool done = false;
				{
					std::lock_guard<std::mutex> lock(marks->m_mutex);
					CPositionMark& row = marks->m_rows[index];
					const _TyReqData& data = reply.GetData();
					if (!reply.GetErrorInfo() && (data.has_quote() || data.query_response().has_quote()))
					{
						const _TyQuoteData& quote = data.has_quote() ? data.quote() : data.query_response().quote();
						std::int64_t time = 0 < quote.exchange_time_ms() ? quote.exchange_time_ms() : quote.receive_time_ms();
						if (!quote.stale() && 0 < time && 0 < quote.last_price() && 0 <= quote.price_scale() && 9 >= quote.price_scale() &&
							(row.m_security.m_code == quote.security().symbol()) &&
							(row.m_security.m_market == static_cast<Exchange>(quote.security().exchange())))
						{
							row.m_marked_value = static_cast<double>(row.m_quantity) * static_cast<double>(quote.last_price()) / std::pow(10.0, quote.price_scale());
							row.m_quote_time = time;
						}
					}
					done = (0 == --marks->m_remaining);
				}
				if (done)
				{
					turn.FinishPositions(reader, account, *marks);
				}
			});
		}
	}

	void ApplyPlan(CHQService& market, const std::string& plan, const std::string& text, const std::string& previousCode, const _TyPositionReader& reader) const
	{
		if (!IsPending())
		{
			return;
		}
		rapidjson::Document document;
		document.Parse(plan.data(), plan.size());
		if (!document.IsObject() || !document.HasMember("tool") || !document["tool"].IsString() ||
			!document.HasMember("arguments") || !document["arguments"].IsObject())
		{
			Finish(_TyChatResponse::COMPLETE, "请说明行情、选股或持仓查询条件。生成策略草稿请提供证券、触发条件和股数，卖出全部请明确注明。");
			return;
		}
		const rapidjson::Value& args = document["arguments"];
		std::string tool(document["tool"].GetString(), document["tool"].GetStringLength());
		if ("analyze_positions" == tool)
		{
			Positions(market, reader);
			return;
		}
		if ("screen_stocks" == tool)
		{
			Screen(market, args);
			return;
		}
		if (!args.HasMember("security") || !args["security"].IsString())
		{
			Finish(_TyChatResponse::COMPLETE, "请指定单只沪深证券的名称或代码。");
			return;
		}
		std::string requested(args["security"].GetString(), args["security"].GetStringLength());
		if (requested.starts_with('#'))
		{
			int index = 0;
			request::ai::StockList screen = CurrentScreen();
			if (!utility::to_number(requested.substr(1), index) || 1 > index || screen.rows_size() < index)
			{
				Finish(_TyChatResponse::COMPLETE, "请用当前选股表格中的序号，或输入证券代码。");
				return;
			}
			const request::ai::Security& reference = screen.rows(index - 1).security();
			requested = reference.code();
			ApplySecurityTool(market, tool, args, requested);
			return;
		}
		if (requested.empty() || 128 < requested.size() || ((previousCode != requested) && (std::string::npos == text.find(requested))))
		{
			Finish(_TyChatResponse::COMPLETE, "请指定单只沪深证券的名称或代码。");
			return;
		}

		ApplySecurityTool(market, tool, args, requested);
	}

	void ApplySecurityTool(CHQService& market, const std::string& tool, const rapidjson::Value& args, const std::string& requested) const
	{
		if ("query_quote" == tool)
		{
			Resolve(market, requested, [turn = *this, &market](const CSecurity& security)
			{
				turn.Query(market, security);
			});
			return;
		}
		const std::string type = tool == "draft_dual_ma" ? "dual_ma_cross" : tool == "draft_take_profit_stop_loss" ? "take_profit_stop_loss"
																		 : tool == "draft_trailing_take_profit"	   ? "trailing_take_profit"
																		 : tool == "draft_price_breakout"		   ? "price_breakout"
																												   : "";
		if (type.empty())
		{
			Finish(_TyChatResponse::COMPLETE, "暂不支持该操作。可查询行情、选股、分析持仓或生成策略草稿。");
			return;
		}
		strategy::_TyParameters parameters;
		std::string error;
		if (!(type == "dual_ma_cross" ? ReadDraftParameters(args, parameters, error) : ReadExitOrBreakout(type, args, parameters, error)))
		{
			Finish(_TyChatResponse::COMPLETE, error);
			return;
		}
		Resolve(market, requested, [turn = *this, type, parameters = std::move(parameters)](const CSecurity& security)
		{
			turn.Draft(security, type, parameters);
		});
	}

	void Query(CHQService& market, const CSecurity& security) const
	{
		if (!IsPending())
		{
			return;
		}
		market.QueryQuote(security, [turn = *this, security](const CRequest& marketReply)
		{
			std::optional<std::pair<int, std::string>> errorInfo = marketReply.GetErrorInfo();
			const _TyReqData& data = marketReply.GetData();
			if (errorInfo || (!data.has_quote() && !data.query_response().has_quote()))
			{
				turn.Finish(_TyChatResponse::FAILED,
					errorInfo && !errorInfo->second.empty() ? errorInfo->second : "未查询到该证券的行情");
				return;
			}

			const _TyQuoteData& quote = data.has_quote() ? data.quote() : data.query_response().quote();
			if (security.m_code != quote.security().symbol() || security.m_market != static_cast<Exchange>(quote.security().exchange()))
			{
				turn.Finish(_TyChatResponse::FAILED, "行情返回的证券与请求不一致，请重新查询。");
				return;
			}
			_TyChatResponse result = MakeReply(turn.m_request, turn.m_conversation, _TyChatResponse::COMPLETE,
				quote.stale() ? "已显示最后可用行情，数据可能已过期。" : "已在右侧显示行情。");
			request::ai::Result* pResult = result.mutable_result();
			pResult->set_result_id(std::to_string(turn.m_request.GetId()));
			pResult->set_data_time_ms(0 < quote.exchange_time_ms() ? quote.exchange_time_ms() : quote.receive_time_ms());
			request::ai::QuoteDetail* pDetail = pResult->mutable_quote_detail();
			request::ai::StockRow* pRow = pDetail->mutable_quote();
			pRow->mutable_security()->set_code(quote.security().symbol());
			pRow->mutable_security()->set_exchange(GetMarketString(static_cast<Exchange>(quote.security().exchange())));
			pRow->mutable_security()->set_name(security.m_name);
			if (0 < quote.last_price() && 0 <= quote.price_scale() && 9 >= quote.price_scale())
			{
				pDetail->set_last_price(static_cast<double>(quote.last_price()) / std::pow(10.0, quote.price_scale()));
				if (0 < quote.pre_close())
				{
					pRow->set_change_percent((static_cast<double>(quote.last_price()) / quote.pre_close() - 1.0) * 100.0);
				}
			}
			turn.Finish(std::move(result));
		});
	}
};

CAIService::CAIService(CHQService& market, _TyPlanner&& planner, _TyPositionReader&& positionReader) : m_state(std::make_shared<CState>()), m_market(market), m_planner(std::move(planner)), m_position_reader(std::move(positionReader))
{
}

void CAIService::Disconnect(net::_TyConnectionId id)
{
	std::lock_guard<std::mutex> lock(m_state->m_mutex);
	m_state->m_conversations.erase(id);
}

void CAIService::OnRequest(const CRequest& req)
{
	net::_TyConnectionId connection = req.GetConnectionId();
	if (_TyRequest::AI_CANCEL == req.GetType())
	{
		const request::ai::CancelRequest& cancel = req.GetData().ai_cancel_request();
		{
			std::lock_guard<std::mutex> lock(m_state->m_mutex);
			const auto mIter = m_state->m_conversations.find(connection);
			if ((m_state->m_conversations.end() != mIter) &&
				(cancel.request_id() == std::to_string(mIter->second.m_pending)) &&
				(cancel.conversation_id().empty() || cancel.conversation_id() == mIter->second.m_id))
			{
				mIter->second.m_pending = 0;
			}
		}
		CRequest response;
		response.SetType(_TyRequest::AI_CANCEL);
		response.SetId(req.GetId());
		net::SendRequest(connection, response);
		return;
	}

	const request::ai::ChatRequest& chat = req.GetData().ai_chat_request();
	if (!req.GetData().has_ai_chat_request() || chat.text().empty() || 1024 < chat.text().size() ||
		std::string::npos != chat.text().find('\0') || chat.request_id() != std::to_string(req.GetId()) || 0 == req.GetId())
	{
		Reply(req, MakeReply(req, chat.conversation_id(), _TyChatResponse::FAILED, "无效的智能量化请求"));
		return;
	}

	std::string conversation;
	std::string previousCode;
	std::string error;
	bool strategyMentioned = (std::string::npos != chat.text().find("策略")) || (std::string::npos != chat.text().find("均线")) ||
							 chat.text().find("止盈") != std::string::npos || chat.text().find("止损") != std::string::npos ||
							 chat.text().find("草稿") != std::string::npos || chat.text().find("突破买入") != std::string::npos;
	CSecurity security = strategyMentioned ? CSecurity{} : ParseSecurity(chat.text());
	{
		std::lock_guard<std::mutex> lock(m_state->m_mutex);
		CState::CConversation& current = m_state->m_conversations[connection];
		if (chat.conversation_id().empty() && (0 == current.m_pending))
		{
			current.m_id = std::to_string(req.GetId());
			current.m_previous_code.clear();
			current.m_screen.Clear();
			current.m_pending_screen.reset();
		}
		if (chat.conversation_id().empty() || chat.conversation_id() == current.m_id)
		{
			conversation = current.m_id;
			if (0 != current.m_pending)
			{
				error = "上一条请求还在处理中";
			}
			else
			{
				current.m_pending = req.GetId();
				previousCode = current.m_previous_code;
			}
		}
		else
		{
			error = "对话已失效，请新建对话";
		}
	}
	if (!error.empty())
	{
		Reply(req, MakeReply(req, conversation, _TyChatResponse::FAILED, error));
		return;
	}
	CTurn turn{ m_state, req, conversation };
	if (!strategyMentioned && ((std::string::npos != chat.text().find("持仓")) || (std::string::npos != chat.text().find("仓位")) ||
								  (std::string::npos != chat.text().find("集中度"))))
	{
		turn.Positions(m_market, m_position_reader);
		return;
	}
	if (security.IsValid())
	{
		turn.Query(m_market, security);
		return;
	}
	if (!m_planner)
	{
		turn.Finish(_TyChatResponse::COMPLETE, "当前支持按单只沪深证券代码查询行情，例如：查 600519 的行情。");
		return;
	}

	bool submitted = m_planner(chat.text(), previousCode, [turn, &market = m_market, text = chat.text(), previousCode, reader = m_position_reader](std::string&& plan, bool succeeded)
	{
		if (!succeeded)
		{
			turn.Finish(_TyChatResponse::FAILED, "模型暂不可用，仍可按证券代码查询行情。");
			return;
		}
		turn.ApplyPlan(market, plan, text, previousCode, reader);
	});
	if (!submitted)
	{
		turn.Finish(_TyChatResponse::FAILED, "模型正在处理其他请求，请稍后重试。");
	}
}
