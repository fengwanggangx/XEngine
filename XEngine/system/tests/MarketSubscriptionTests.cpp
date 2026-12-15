// Offline transport for exercising the real CHQService state machine.
// This executable never links or starts the production Session implementation.
#include "../CHQService.h"
#include "../../ai/CAIService.h"
#include "../CSession.h"
#include "../../network/CNetTools.h"
#include "../../request/RequestCenter.h"
#include "../../request/request.pb.h"
#include "../../request/v1/market.pb.h"
#include <iostream>
#include <stdexcept>

namespace
{
	std::vector<CRequest> sent;
	std::vector<CRequest> responses;
	std::vector<net::_TyConnectionId> responseIds;
	bool sendAccepted{ true };
	bool authenticated{ true };

	void Check(bool condition, const char* message)
	{
		if (!condition)
		{
			throw std::runtime_error(message);
		}
	}

	CRequest Reply(const CRequest& request, bool accepted = true)
	{
		CRequest reply;
		reply.SetId(request.GetId());
		reply.SetType(request.GetType());
		_TySubscriptionAck ack;
		CRequest::_TyExtraRows rows;
		if (request.GetExtraData("subscriptions").empty())
		{
			rows.emplace_back(std::unordered_map<std::string, std::string>{ { "security", request.GetExtraData("security") }, { "channel", request.GetExtraData("channel") } });
		}
		else
		{
			Check(request.GetExtraData("subscriptions", rows), "upstream batch parses");
		}
		for (const auto& row : rows)
		{
			hqmarket::market::v1::SubscriptionResult* result = ack.add_results();
			result->mutable_security()->set_symbol(row.at("security").substr(0, row.at("security").find('.')));
			result->mutable_security()->set_exchange(hqmarket::market::v1::SSE);
			result->set_channel(static_cast<hqmarket::market::v1::Channel>(ParseChannel(row.at("channel"))));
			result->set_accepted(accepted);
			result->set_reason(accepted ? "" : "test rejection");
		}
		reply.SetData(ack);
		return reply;
	}

	CRequest ClientRequest(const CQuoteInfo& quote, bool subscribe, _TyRequestId id)
	{
		CRequest request = subscribe ? request::Subscription(quote) : request::UnSubscription(quote);
		request.SetConnectionId(7070);
		request.SetId(id);
		return request;
	}
} // namespace

// The forward-declared transport is never instantiated by this test Session.
namespace net
{
	class CTcpClient
	{
	};

	bool SendRequest(_TyConnectionId id, const CRequest& request)
	{
		responseIds.emplace_back(id);
		responses.emplace_back(request);
		return true;
	}

	void SetError(CRequest& request, int code, const std::string& message)
	{
		request.SetErrorInfo(code, message);
	}

	void SendError(_TyConnectionId id, const CRequest& request, int code, const std::string& message)
	{
		CRequest response = request;
		response.SetErrorInfo(code, message);
		SendRequest(id, response);
	}
} // namespace net

CSession::CSession(const CLoginInfo& info) : m_login(info)
{
}

CSession::~CSession() = default;

bool CSession::IsAuthenticated() const
{
	return authenticated;
}

bool CSession::SendRequest(const CRequest& request)
{
	sent.emplace_back(request);
	return sendAccepted;
}

class CMarketSubscriptionTests
{
public:
	static void Run()
	{
		CQuoteInfo quote("600519", Exchange::sse, Channel::quote);
		{
			CSubscriptionMgr subscriptions;
			std::string client = FmtHQSubID(HQOrigin::Client, 7070);
			std::string strategy = FmtHQSubID(HQOrigin::Strategy, 7070);
			Check("client_7070" == client && "strategy_7070" == strategy, "subscriber keys preserve type and numeric id");
			HQOrigin type = HQOrigin::Unknown;
			std::uint64_t id = 0;
			Check(ParseHQSubID(client, type, id) && HQOrigin::Client == type && 7070 == id, "client subscriber key parses");
			Check(ParseHQSubID("strategy_18446744073709551615", type, id) && HQOrigin::Strategy == type && UINT64_MAX == id, "subscriber keys preserve the full uint64 id range");
			Check(!ParseHQSubID("client_18446744073709551616", type, id) && !ParseHQSubID("client_7070extra", type, id) && !ParseHQSubID("client_07070", type, id), "malformed or noncanonical subscriber keys are rejected");
			Check(1 == subscriptions.Subscribe(client, { quote }).size(), "first typed subscriber requires upstream subscription");
			Check(subscriptions.Subscribe(strategy, { quote }).empty(), "same numeric strategy id shares upstream without aliasing client");
			subscriptions.Subscribe(strategy, { quote });
			Check(2 == subscriptions.GetSubscriptionCount(quote), "typed subscribers deduplicate by both type and id");
			Check(subscriptions.RemoveSubscriber(client).empty() && subscriptions.IsSubscribed(strategy, quote), "client release preserves same-id strategy");
			Check(1 == subscriptions.RemoveSubscriber(strategy).size(), "last typed subscriber releases upstream");
		}
		CSession session(CLoginInfo{});
		{
			CHQService market(&session);
			CAIService ai(market);
			CRequest question;
			question.SetId(1001);
			question.SetConnectionId(7070);
			question.SetType(_TyRequest::AI_CHAT);
			request::ai::ChatRequest chat;
			chat.set_request_id("1001");
			chat.set_text("600519");
			question.SetData(chat);
			ai.OnRequest(question);
			Check(!sent.empty() && _TyRequest::MARKET_QUOTE_QUERY == sent.back().GetType(), "AI sends quote request");
			Check("600519.SSE" == sent.back().GetExtraData("security"), "AI routes selected security");

			CRequest marketReply;
			marketReply.SetId(sent.back().GetId());
			marketReply.SetType(_TyRequest::MARKET_QUOTE_QUERY);
			_TyQueryResponse data;
			_TyQuoteData* pQuote = data.mutable_quote();
			pQuote->mutable_security()->set_symbol("600519");
			pQuote->mutable_security()->set_exchange(hqmarket::market::v1::SSE);
			pQuote->set_last_price(12345);
			pQuote->set_pre_close(12000);
			pQuote->set_price_scale(2);
			marketReply.SetData(data);
			Check(market.OnReply(marketReply), "AI quote response routed");
			Check(!responses.empty() && 7070 == responseIds.back() && 1001 == responses.back().GetId(), "AI result returns to requester");
			const request::ai::ChatResponse& result = responses.back().GetData().ai_chat_response();
			Check("1001" == result.conversation_id() && result.result().has_quote_detail(), "AI result type and session");
			Check(123.45 == result.result().quote_detail().last_price(), "AI quote price is decoded");

			question.SetId(1002);
			chat.set_request_id("1002");
			chat.set_conversation_id("1001");
			question.SetData(chat);
			ai.OnRequest(question);
			marketReply.SetId(sent.back().GetId());
			CRequest cancel;
			cancel.SetConnectionId(7070);
			cancel.SetType(_TyRequest::AI_CANCEL);
			request::ai::CancelRequest cancelData;
			cancelData.set_request_id("1002");
			cancelData.set_conversation_id("1001");
			cancel.SetData(cancelData);
			ai.OnRequest(cancel);
			responses.clear();
			responseIds.clear();
			Check(market.OnReply(marketReply) && responses.empty(), "cancelled AI result is discarded");
			question.SetId(1003);
			chat.set_request_id("1003");
			question.SetData(chat);
			ai.OnRequest(question);
			marketReply.SetId(sent.back().GetId());
			data.mutable_quote()->mutable_security()->set_symbol("600000");
			marketReply.SetData(data);
			Check(market.OnReply(marketReply) && responses.size() == 1 &&
					  responses.back().GetData().ai_chat_response().status() == request::ai::ChatResponse::FAILED &&
					  !responses.back().GetData().ai_chat_response().has_result(),
				"wrong symbol must not become follow-up context");
			responses.clear();
			responseIds.clear();
			sent.clear();
		}
		{
			CHQService market(&session);
			CAIService ai(market, [](const std::string& text, const std::string& previousCode, CAIService::_TyPlanHandler&& handler)
			{
				if ("Quote Example Stock" == text)
				{
					Check(previousCode.empty(), "new conversation starts without a security");
					handler(R"({"tool":"query_quote","arguments":{"security":"Example Stock"}})", true);
				}
				else
				{
					Check("600519" == previousCode, "follow-up receives verified security");
					if ("Draft crossover" == text)
					{
						handler(R"({"tool":"draft_dual_ma","arguments":{"security":"600519","short_window":5,"long_window":20,"bar_period":"1d","buy_value":100}})", true);
					}
					else if ("Draft invalid crossover 600519 行情策略" == text)
					{
						handler(R"({"tool":"draft_dual_ma","arguments":{"security":"600519","short_window":20,"long_window":5,"bar_period":"1d","buy_value":100}})", true);
					}
					else
					{
						handler(R"({"tool":"query_quote","arguments":{"security":"000001"}})", true);
					}
				}
				return true;
			});

			CRequest question;
			question.SetId(1010);
			question.SetConnectionId(7070);
			question.SetType(_TyRequest::AI_CHAT);
			request::ai::ChatRequest chat;
			chat.set_request_id("1010");
			chat.set_text("Quote Example Stock");
			question.SetData(chat);
			ai.OnRequest(question);
			Check(!sent.empty() && _TyRequest::MARKET_SECURITIES_QUERY == sent.back().GetType(), "AI resolves model name using market directory");

			CRequest directory;
			directory.SetId(sent.back().GetId());
			directory.SetType(sent.back().GetType());
			_TySecurityList list;
			hqmarket::market::v1::SecurityInfo* pInfo = list.add_securities();
			pInfo->set_name("Example Stock");
			pInfo->mutable_security()->set_symbol("600519");
			pInfo->mutable_security()->set_exchange(hqmarket::market::v1::SSE);
			directory.SetData(list);
			Check(market.OnReply(directory) && "600519.SSE" == sent.back().GetExtraData("security"), "verified name resolves to code");

			CRequest quoteReply;
			quoteReply.SetId(sent.back().GetId());
			quoteReply.SetType(sent.back().GetType());
			_TyQuoteData quoteData;
			quoteData.mutable_security()->CopyFrom(pInfo->security());
			quoteData.set_last_price(12345);
			quoteData.set_price_scale(2);
			quoteReply.SetData(quoteData);
			Check(market.OnReply(quoteReply) && !responses.empty(), "named AI quote returns");
			Check("Example Stock" == responses.back().GetData().ai_chat_response().result().quote_detail().quote().security().name(), "quote retains verified name");

			question.SetId(1011);
			chat.set_request_id("1011");
			chat.set_conversation_id("1010");
			chat.set_text("What is its price now?");
			question.SetData(chat);
			std::size_t requests = sent.size();
			ai.OnRequest(question);
			Check(requests == sent.size(), "unmentioned and unverified model code is rejected");
			Check(!responses.back().GetData().ai_chat_response().has_result(), "invalid model result becomes clarification");

			question.SetId(1012);
			chat.set_request_id("1012");
			chat.set_text("Draft crossover");
			question.SetData(chat);
			ai.OnRequest(question);
			const request::ai::Result& result = responses.back().GetData().ai_chat_response().result();
			Check(result.has_strategy_draft() && "600519" == result.strategy_draft().security().code(), "draft references verified quote security");
			Check("1d" == result.strategy_draft().parameters().at("bar_period"), "draft preserves requested period");
			Check(requests == sent.size(), "draft performs no upstream action for verified security");

			question.SetId(1013);
			chat.set_request_id("1013");
			chat.set_text("Draft invalid crossover 600519 行情策略");
			question.SetData(chat);
			ai.OnRequest(question);
			Check(!responses.back().GetData().ai_chat_response().has_result(), "invalid window order is rejected");
			sent.clear();
			responses.clear();
			responseIds.clear();
		}
		{
			CHQService market(&session);
			CAIService ai(market, [](const std::string& text, const std::string&, CAIService::_TyPlanHandler&& handler)
			{
				if (text.starts_with("{"))
				{
					handler(std::string(text), true);
				}
				else if ("exclude ST" == text)
				{
					handler(R"({"tool":"screen_stocks","arguments":{"exclude_st":true}})", true);
				}
				else if ("draft second" == text)
				{
					handler(R"({"tool":"draft_dual_ma","arguments":{"security":"#2","short_window":5,"long_window":20,"bar_period":"1d","buy_value":100}})", true);
				}
				else if ("volume ratio two" == text)
				{
					handler(R"({"tool":"screen_stocks","arguments":{"minimum_volume_ratio":2}})", true);
				}
				else
				{
					handler(R"({"tool":"screen_stocks","arguments":{"breakout_days":20,"needs_volume_threshold":true}})", true);
				}
				return true;
			});
			CRequest question;
			question.SetType(_TyRequest::AI_CHAT);
			question.SetConnectionId(7070);
			request::ai::ChatRequest chat;
			question.SetId(1020);
			chat.set_request_id("1020");
			chat.set_text("Breakout with volume");
			question.SetData(chat);
			ai.OnRequest(question);
			Check(sent.empty() && !responses.back().GetData().ai_chat_response().has_result(), "screen asks for missing volume threshold");
			question.SetId(1019);
			chat.set_request_id("1019");
			chat.set_conversation_id("1020");
			chat.set_text("volume ratio two");
			question.SetData(chat);
			ai.OnRequest(question);
			Check(!sent.empty() && _TyRequest::MARKET_STOCK_SCREEN_QUERY == sent.back().GetType(), "screen request routes to HQMarket");
			Check("20" == sent.back().GetExtraData("breakout_days"), "screen sends the requested window");
			CRequest upstream;
			upstream.SetType(_TyRequest::MARKET_STOCK_SCREEN_QUERY);
			upstream.SetId(sent.back().GetId());
			upstream.SetExtraData("screen_rows", CRequest::_TyExtraRows{
													 { { "code", "600519" }, { "exchange", "SSE" } },
													 { { "code", "000001" }, { "exchange", "SZSE" } } });
			upstream.SetExtraData("match_count", "2");
			upstream.SetExtraData("missing_data_count", "1");
			upstream.SetExtraData("universe_count", "3");
			upstream.SetExtraData("data_time_ms", "1234");
			Check(market.OnReply(upstream), "screen result routes back to the conversation");
			Check(responses.back().GetData().ai_chat_response().result().stock_list().rows_size() == 2, "screen rows reach the client");

			question.SetId(1021);
			chat.set_request_id("1021");
			chat.set_conversation_id("1020");
			chat.set_result_id("1019");
			chat.set_text("exclude ST");
			question.SetData(chat);
			ai.OnRequest(question);
			Check("20" == sent.back().GetExtraData("breakout_days") && "1" == sent.back().GetExtraData("exclude_st"),
				"follow-up merges previous and new constraints");
			upstream.SetId(sent.back().GetId());
			Check(market.OnReply(upstream), "refined results route back");

			question.SetId(1022);
			chat.set_request_id("1022");
			chat.set_result_id("1021");
			chat.set_text("draft second");
			question.SetData(chat);
			ai.OnRequest(question);
			Check("000001" == responses.back().GetData().ai_chat_response().result().strategy_draft().security().code(),
				"draft uses the second security in the named result");
			int draftId = 1050;
			auto checkDraft = [&](const std::string& plan, const std::string& expected)
			{
				question.SetId(++draftId);
				chat.set_request_id(std::to_string(draftId));
				chat.set_text(plan);
				question.SetData(chat);
				auto count = responses.size();
				ai.OnRequest(question);
				Check(responses.size() == count + 1, "draft must complete locally");
				const auto& result = responses.back().GetData().ai_chat_response().result();
				if (result.has_strategy_draft() != !expected.empty() || result.strategy_draft().strategy_type() != expected)
				{
					std::cerr << "Draft case " << draftId << ": " << responses.back().GetData().ai_chat_response().reply() << std::endl;
					Check(false, "incorrect strategy draft or invalid plan accepted");
				}
				if (!expected.empty())
				{
					Check(result.strategy_draft().parameters().at("auto_rearm") == "0", "draft cannot automatically rearm");
				}
			};
			checkDraft(R"({"tool":"draft_take_profit_stop_loss","arguments":{"security":"#2","take_profit_mode":"percent","take_profit_value":"10","stop_loss_mode":"percent","stop_loss_value":"5","sell_all":true}})", "take_profit_stop_loss");
			checkDraft(R"({"tool":"draft_trailing_take_profit","arguments":{"security":"#1","activation_mode":"price","activation_value":"20","drawdown_mode":"percent","drawdown_value":"3","sell_value":100}})", "trailing_take_profit");
			checkDraft(R"({"tool":"draft_price_breakout","arguments":{"security":"#1","direction":"up","trigger_price":"12.50","action":"buy","buy_value":100}})", "price_breakout");
			checkDraft(R"({"tool":"draft_price_breakout","arguments":{"security":"#1","direction":"down","trigger_price":"12","action":"sell","sell_all":true}})", "price_breakout");
			checkDraft(R"({"tool":"draft_price_breakout","arguments":{"security":"#1","direction":"up","trigger_price":"12","action":"buy"}})", "");
			checkDraft(R"({"tool":"draft_take_profit_stop_loss","arguments":{"security":"#1","stop_loss_mode":"percent","stop_loss_value":"100","sell_all":true}})", "");
			checkDraft(R"({"tool":"draft_trailing_take_profit","arguments":{"security":"#1","activation_mode":"price","activation_value":"20","drawdown_mode":"percent","drawdown_value":"3","auto_rearm":"1","sell_all":true}})", "");
			chat.set_result_id("1019");
			checkDraft(R"({"tool":"draft_price_breakout","arguments":{"security":"#1","direction":"up","trigger_price":"12.50","action":"buy","buy_value":100}})", "");
			sent.clear();
			responses.clear();
			responseIds.clear();
		}
		{
			CHQService market(&session);
			std::uint64_t version = 1;
			CAIService ai(market, {}, [&version](net::_TyConnectionId connection, const _TyAccount& account) -> std::optional<CAIService::_TyPositionBook>
			{
				if ((7070 != connection) || (_TyAccount{ 1, "000123" } != account))
				{
					return std::nullopt;
				}
				CAIService::_TyPositionBook book;
				book.m_version = version;
				book.m_epoch = 1;
				book.m_time = 100;
				trade::CPosition& stock = book.m_positions.emplace_back();
				stock.m_security = "600519.SSE";
				stock.m_total = 100;
				stock.m_cost = 100000;
				return book;
			});

			CRequest question;
			question.SetId(1050);
			question.SetConnectionId(7070);
			question.SetType(_TyRequest::AI_CHAT);
			request::ai::ChatRequest chat;
			chat.set_request_id("1050");
			chat.set_text("分析持仓");
			question.SetData(chat);
			WriteAccountIdentity({ 1, "000999" }, question);
			ai.OnRequest(question);
			Check(sent.empty() && !responses.back().GetData().ai_chat_response().has_result(), "position lookup rejects an unowned account");

			question.SetId(1051);
			chat.set_request_id("1051");
			chat.set_conversation_id("1050");
			question.SetData(chat);
			WriteAccountIdentity({ 1, "000123" }, question);
			ai.OnRequest(question);
			Check(!sent.empty() && "600519.SSE" == sent.back().GetExtraData("security"), "owned position is marked from HQMarket");
			CRequest quoteReply;
			quoteReply.SetId(sent.back().GetId());
			quoteReply.SetType(_TyRequest::MARKET_QUOTE_QUERY);
			_TyQuoteData quoteData;
			quoteData.mutable_security()->set_symbol("600519");
			quoteData.mutable_security()->set_exchange(hqmarket::market::v1::SSE);
			quoteData.set_exchange_time_ms(120);
			quoteData.set_last_price(1234);
			quoteData.set_price_scale(2);
			quoteReply.SetData(quoteData);
			Check(market.OnReply(quoteReply), "position mark is correlated");
			const request::ai::PositionSummary& summary = responses.back().GetData().ai_chat_response().result().position_summary();
			Check(1 == summary.rows_size() && 1234 == summary.market_value() && 234 == summary.profit_loss(), "position value and P/L use share quantity and cent cost");
			Check(100 == summary.rows(0).weight_percent() && "****0123" == summary.account_label(), "weight and masked account are returned");

			question.SetId(1052);
			chat.set_request_id("1052");
			question.SetData(chat);
			ai.OnRequest(question);
			quoteReply.SetId(sent.back().GetId());
			++version;
			Check(market.OnReply(quoteReply) && !responses.back().GetData().ai_chat_response().has_result(), "changed position snapshot is rejected");

			question.SetId(1053);
			chat.set_request_id("1053");
			question.SetData(chat);
			ai.OnRequest(question);
			quoteReply.SetId(sent.back().GetId());
			quoteData.set_stale(true);
			quoteReply.SetData(quoteData);
			Check(market.OnReply(quoteReply), "stale quote completes position analysis");
			const request::ai::PositionSummary& partial = responses.back().GetData().ai_chat_response().result().position_summary();
			Check(1 == partial.rows_size() && 1 == partial.unpriced_count() && !partial.has_market_value() &&
					  !partial.rows(0).has_weight_percent(),
				"stale quote cannot produce position totals or weights");
			sent.clear();
			responses.clear();
			responseIds.clear();
		}
		{
			CHQService market(&session);
			market.Subscribe(HQOrigin::Strategy, 7070, { quote });
			market.OnRequest(ClientRequest(quote, true, 90));
			market.OnReply(Reply(sent.back()));
			responses.clear();
			responseIds.clear();
			_TyQuoteData data;
			data.mutable_security()->set_symbol("600519");
			data.mutable_security()->set_exchange(hqmarket::market::v1::SSE);
			CRequest push;
			push.SetId(0);
			push.SetType(_TyRequest::MARKET_QUOTE_PUSH);
			push.SetData(data);
			market.OnReply(push);
			Check(1 == responses.size() && 7070 == responseIds.front(), "only client subscribers are sent network pushes");
			market.HandleClientDisconnected(7070);
			Check(1 == sent.size() && market.m_subscriptions.IsSubscribed(FmtHQSubID(HQOrigin::Strategy, 7070), quote), "client disconnect cannot release a same-id strategy");
			market.Release(HQOrigin::Strategy, 7070);
			Check(2 == sent.size() && _TyRequest::MARKET_UNSUBSCRIBE == sent.back().GetType(), "shared upstream releases only after both typed users leave");
		}
		sent.clear();
		responses.clear();
		{
			CHQService market(&session);
			market.Subscribe(HQOrigin::Strategy, 1, { quote });
			market.Subscribe(HQOrigin::Strategy, 2, { quote });
			Check(1 == sent.size(), "strategies share one upstream subscribe");
			market.OnRequest(ClientRequest(quote, true, 101));
			Check(responses.empty(), "terminal joining an in-flight strategy subscription waits for ACK");
			Check(!market.m_upstream_subscriptions.at(quote.String()).m_confirmed, "write success does not confirm subscription");
			market.OnReply(Reply(sent.back()));
			Check(1 == responses.size() && !responses.back().GetErrorInfo().has_value(), "shared ACK completes terminal subscription");
			market.Release(HQOrigin::Strategy, 1);
			market.OnRequest(ClientRequest(quote, false, 102));
			Check(1 == sent.size(), "terminal unsubscribe and first strategy stop retain the other strategy");
			market.Release(HQOrigin::Strategy, 2);
			Check(2 == sent.size() && _TyRequest::MARKET_UNSUBSCRIBE == sent.back().GetType(), "last consumer sends one unsubscribe");
			CRequest unsubscribe = sent.back();
			market.Subscribe(HQOrigin::Strategy, 3, { quote });
			Check(2 == sent.size(), "new demand waits for an in-flight unsubscribe");
			market.OnReply(Reply(unsubscribe));
			Check(3 == sent.size() && _TyRequest::MARKET_SUBSCRIBE == sent.back().GetType(), "unsubscribe ACK resubscribes new demand");
			Check(!market.OnReply(Reply(unsubscribe)), "duplicate ACK cannot complete a newer operation");
			market.OnReply(Reply(sent.back()));
			market.OnRequest(ClientRequest(quote, true, 103));
			Check(4 == sent.size(), "terminal joining confirmed demand requests a fresh HQMarket snapshot");
			market.OnReply(Reply(sent.back()));
			market.HandleClientDisconnected(7070);
			Check(4 == sent.size(), "terminal disconnect retains the strategy subscription");
			market.OnSessionState(SessionState::Disconnected, "offline");
			Check(!market.m_upstream_subscriptions.at(quote.String()).m_confirmed, "disconnect invalidates confirmation");
			market.OnSessionState(SessionState::Ready, "");
			Check(5 == sent.size(), "reconnect restores shared strategy demand exactly once");
			market.OnReply(Reply(sent.back()));
			market.Release(HQOrigin::Strategy, 3);
			market.OnReply(Reply(sent.back()));
			Check(market.m_upstream_subscriptions.empty(), "last unsubscribe ACK releases upstream state");
		}
		sent.clear();
		responses.clear();
		{
			CHQService market(&session);
			market.OnRequest(ClientRequest(quote, true, 150));
			market.OnReply(Reply(sent.back()));
			market.Subscribe(HQOrigin::Strategy, 1, { quote });
			Check(1 == sent.size(), "strategy reuses an already confirmed terminal subscription");
			CQuoteInfo depth("600519", Exchange::sse, Channel::depth);
			market.Subscribe(HQOrigin::Strategy, 2, { depth });
			Check(2 == sent.size(), "different channels have independent upstream subscriptions");
			market.OnReply(Reply(sent.back()));
			market.Release(HQOrigin::Strategy, 2);
			Check(3 == sent.size() && "depth" == sent.back().GetExtraData("channel"), "depth release does not affect quote demand");
			market.OnReply(Reply(sent.back()));
			market.OnRequest(ClientRequest(quote, false, 151));
			Check(3 == sent.size(), "terminal release retains strategy quote demand");
			market.Release(HQOrigin::Strategy, 1);
			Check(4 == sent.size(), "last quote consumer releases the remaining channel");
		}
		sent.clear();
		responses.clear();
		{
			CHQService market(&session);
			market.OnRequest(ClientRequest(quote, true, 201));
			market.Subscribe(HQOrigin::Strategy, 1, { quote });
			market.OnReply(Reply(sent.back(), false));
			Check(responses.back().GetErrorInfo().has_value(), "per-item rejection fails terminal even without top-level error");
			Check(!market.m_subscriptions.IsSubscribed(FmtHQSubID(HQOrigin::Client, 7070), quote), "rejection rolls back terminal demand");
			Check(market.HasDemand(quote) && !market.m_upstream_subscriptions.at(quote.String()).m_confirmed, "strategy demand remains unconfirmed for reconnect");
			market.OnSessionState(SessionState::Disconnected, "offline");
			market.OnSessionState(SessionState::Ready, "");
			Check(2 == sent.size(), "reconnect retries retained strategy demand");
			market.OnReply(Reply(sent.back()));
			market.Release(HQOrigin::Strategy, 1);
		}
		sent.clear();
		responses.clear();
		{
			CHQService market(&session);
			market.OnRequest(ClientRequest(quote, true, 301));
			CRequest stale = sent.back();
			market.OnRequest(ClientRequest(quote, false, 302));
			market.OnRequest(ClientRequest(quote, true, 303));
			market.OnReply(Reply(stale));
			Check(market.m_subscriptions.IsSubscribed(FmtHQSubID(HQOrigin::Client, 7070), quote), "superseded request cannot remove fresh terminal demand");
			Check(303 == responses.back().GetId() && !responses.back().GetErrorInfo().has_value(), "latest terminal request receives the ACK");
			market.HandleClientDisconnected(7070);
		}
		sent.clear();
		responses.clear();
		{
			CHQService market(&session);
			market.Subscribe(HQOrigin::Strategy, 1, { quote });
			market.OnRequest(ClientRequest(quote, true, 401));
			market.m_upstream_subscriptions.at(quote.String()).m_deadline = std::chrono::steady_clock::time_point::min();
			market.ExpirePendingSubscriptions();
			Check(responses.back().GetErrorInfo().has_value(), "timeout completes terminal waiter");
			Check(market.HasDemand(quote), "terminal timeout preserves strategy demand");
			market.Release(HQOrigin::Strategy, 1);
		}
		sent.clear();
		responses.clear();
		{
			CHQService market(&session);
			market.OnSessionState(SessionState::Disconnected, "offline");
			market.Subscribe(HQOrigin::Strategy, 1, { quote });
			Check(sent.empty(), "offline strategy demand does not write to the session");
			market.Release(HQOrigin::Strategy, 1);
			market.OnSessionState(SessionState::Ready, "");
			Check(sent.empty(), "strategy stopped offline is not restored on reconnect");
		}
		sent.clear();
		responses.clear();
		{
			CHQService market(&session);
			CRequest batch;
			batch.SetConnectionId(7070);
			batch.SetId(450);
			batch.SetType(_TyRequest::MARKET_SUBSCRIBE);
			CRequest::_TyExtraRows rows{
				{ { "security", "600519.SSE" }, { "channel", "quote" } },
				{ { "security", "600000.SSE" }, { "channel", "quote" } }
			};
			batch.SetExtraData("subscriptions", rows);
			market.OnRequest(batch);
			Check(1 == sent.size() && responses.empty(), "client batch uses one upstream request and waits for ACK");
			CRequest reply = Reply(sent.front());
			_TySubscriptionAck ack = reply.GetData().subscription_ack();
			ack.mutable_results(0)->set_accepted(false);
			ack.mutable_results(0)->set_reason("test rejection");
			reply.SetData(ack);
			market.OnReply(reply);
			Check(responses.back().GetErrorInfo().has_value(), "one rejected batch item fails the request");
			Check(2 == sent.size() && _TyRequest::MARKET_UNSUBSCRIBE == sent.back().GetType(), "accepted item in a rolled-back batch is released upstream");
			market.OnReply(Reply(sent.back()));
			Check(market.m_upstream_subscriptions.empty(), "batch rollback leaves no orphan subscriptions");
		}

		sent.clear();
		responses.clear();
		{
			CHQService market(&session);
			CRequest batch;
			batch.SetConnectionId(7070);
			batch.SetId(460);
			batch.SetType(_TyRequest::MARKET_SUBSCRIBE);
			CRequest::_TyExtraRows rows{
				{ { "security", "600519.SSE" }, { "channel", "quote" } },
				{ { "security", "600000.SSE" }, { "channel", "quote" } },
				{ { "security", "600519.SSE" }, { "channel", "quote" } }
			};
			batch.SetExtraData("subscriptions", rows);
			market.OnRequest(batch);
			Check(1 == sent.size(), "duplicate securities share one upstream batch");
			CRequest reply = Reply(sent.back());
			Check(2 == reply.GetData().subscription_ack().results_size(), "upstream batch deduplicates securities");
			market.OnReply(reply);
			Check(1 == responses.size() && !responses.back().GetErrorInfo().has_value(), "all batch results complete the client ACK");
			batch.SetId(461);
			batch.SetConnectionId(8080);
			market.OnRequest(batch);
			Check(2 == sent.size(), "new client refreshes cached snapshots with one upstream batch");
			reply = Reply(sent.back());
			_TySubscriptionAck ack = reply.GetData().subscription_ack();
			ack.mutable_results()->RemoveLast();
			reply.SetData(ack);
			market.OnReply(reply);
			Check(responses.back().GetErrorInfo().has_value(), "missing batch result fails the new request");
			Check(market.m_subscriptions.IsSubscribed(FmtHQSubID(HQOrigin::Client, 7070), quote), "failed snapshot refresh preserves existing subscriber");
		}
		sent.clear();
		responses.clear();
		{
			CHQService market(&session);
			sendAccepted = false;
			market.OnRequest(ClientRequest(quote, true, 501));
			Check(responses.back().GetErrorInfo().has_value() && !market.m_subscriptions.IsSubscribed(FmtHQSubID(HQOrigin::Client, 7070), quote), "write failure completes and rolls back terminal request");
			sendAccepted = true;
		}
	}
};

int main()
{
	try
	{
		CMarketSubscriptionTests::Run();
		std::cout << "Market subscription tests passed\n";
		return 0;
	}
	catch (const std::exception& error)
	{
		std::cerr << error.what() << '\n';
		return 1;
	}
}
