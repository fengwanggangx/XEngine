"""Offline tests for the embedded planner. No model credentials required."""
import json
import unittest
from unittest.mock import Mock

import agent


def route(name, arguments):
    model = Mock()
    model.chat.return_value = [[{"function_call": {"name": name, "arguments": arguments}}]]
    return agent.select_tool(model, "测试")


class PlannerTests(unittest.TestCase):
    def test_result_reference(self):
        for text in ("查第 2 只的行情", "请帮我看选股结果中的第2只股票现价？", "#2多少钱", "再看第2只", "再查 #2"):
            plan = json.loads(agent.plan_turn("", "", text, "600519"))
            self.assertEqual(plan, {"tool": "query_quote", "arguments": {"security": "#2"}})

    def test_verified_followup(self):
        plan = json.loads(agent.plan_turn("", "", "刚才那只现在多少钱？", "000001"))
        self.assertEqual(plan["arguments"]["security"], "000001")

    def test_no_partial_match(self):
        for text in ("第2只", "买入第2只", "第0只行情", "第2只行情并且下单", "第2只和第3只行情"):
            self.assertIsNone(agent._quote_reference(text))

    def test_valid_tools(self):
        for name, args in (
            ("query_quote", {"security": "贵州茅台"}),
            ("analyze_positions", {}),
            ("screen_stocks", {"exclude_st": False, "minimum_volume_ratio": 1.5}),
            ("draft_dual_ma", {"security": "#2", "short_window": 5, "long_window": 20,
                               "bar_period": "1d", "buy_value": 100}),
        ):
            self.assertEqual(json.loads(route(name, json.dumps(args)))["arguments"], args)

    def test_exit_and_breakout_drafts(self):
        for name, fields in (
            ("draft_take_profit_stop_loss", {"take_profit_mode": "percent", "take_profit_value": "8.5", "sell_all": True}),
            ("draft_trailing_take_profit", {"activation_mode": "price", "activation_value": "20",
                                            "drawdown_mode": "amount", "drawdown_value": "2", "sell_value": 100}),
            ("draft_price_breakout", {"direction": "up", "action": "buy", "trigger_price": "10.25", "buy_value": 100}),
            ("draft_price_breakout", {"direction": "down", "action": "sell", "trigger_price": "9", "sell_all": True}),
        ):
            args = {"security": "#2", **fields}
            self.assertEqual(json.loads(route(name, json.dumps(args)))["arguments"], args)
            self.assertEqual(route(name, json.dumps({**args, "auto_rearm": True})), "")

    def test_incomplete_or_conflicting_drafts(self):
        base = {"security": "#1", "trigger_price": "10", "direction": "up", "action": "buy"}
        for extra in ({}, {"buy_value": 0}, {"buy_value": 100, "sell_all": True},
                      {"action": "sell", "sell_value": 100, "sell_all": True},
                      {"buy_value": 100, "trigger_price": "10元"}):
            self.assertEqual(route("draft_price_breakout", json.dumps({**base, **extra})), "")
        for extra in ({}, {"stop_loss_value": "5"}, {"take_profit_mode": "price"}):
            args = {"security": "#2", "sell_all": True, **extra}
            self.assertEqual(route("draft_take_profit_stop_loss", json.dumps(args)), "")

    def test_sdk_message_objects(self):
        model = Mock()
        message = Mock()
        message.model_dump.return_value = {"function_call": {"name": "query_quote", "arguments": '{"security":"600519"}'}}
        model.chat.return_value = [[message]]
        self.assertEqual(json.loads(agent.select_tool(model, "600519"))["tool"], "query_quote")

    def test_invalid_arguments(self):
        for raw in ('{"breakout_days":true}', '{"breakout_days":61}', '{"exclude_st":1}',
                    '{"minimum_volume_ratio":0}', '{"minimum_volume_ratio":NaN}',
                    '{"minimum_volume_ratio":1e999}', '{"exclude_st":true,"exclude_st":false}',
                    '[]', 'bad json', None):
            self.assertEqual(route("screen_stocks", raw), "")

    def test_reject_unapproved_actions(self):
        for name, raw in (("order", "{}"), ("analyze_positions", '{"account":"other"}'),
                          ("query_quote", "{}"), ("draft_dual_ma", '{"activate":true}')):
            self.assertEqual(route(name, raw), "")

    def test_ambiguous_or_malformed_response(self):
        model = Mock()
        call = {"function_call": {"name": "analyze_positions", "arguments": "{}"}}
        for response in (None, [], [None], [call, call], [{"function_call": {}}]):
            model.chat.return_value = [response]
            self.assertEqual(agent.select_tool(model, "测试"), "")
