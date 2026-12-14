"""Synchronous model entry point for the embedded Python worker thread."""

import json
import math
import re


_MAX_TOOL_ROUNDS = 4


def run_turn(model, messages, tools, invoke_tool, cancelled):
    """Run one turn using a Qwen-Agent chat model and a host tool callback."""
    conversation = list(messages)
    allowed_tools = {tool["name"] for tool in tools}
    result_id = None
    for round_index in range(_MAX_TOOL_ROUNDS + 1):
        if cancelled():
            return {"status": "cancelled", "reply": ""}

        responses = []
        for responses in model.chat(
            messages=conversation,
            functions=tools if round_index < _MAX_TOOL_ROUNDS else [],
            stream=True,
        ):
            if cancelled():
                return {"status": "cancelled", "reply": ""}
        responses = _messages(responses)
        if not responses:
            raise RuntimeError("The model returned no response")

        conversation.extend(responses)
        calls = [
            message for message in responses
            if message.get("function_call")
        ]
        if not calls:
            answer = "\n".join(
                message["content"] for message in responses
                if isinstance(message.get("content"), str) and message["content"]
            )
            if not answer:
                raise RuntimeError("The model returned no reply")
            return {"status": "complete", "reply": answer, "result_id": result_id}

        if round_index == _MAX_TOOL_ROUNDS:
            raise RuntimeError("The model exceeded the tool round limit")
        for message in calls:
            if cancelled():
                return {"status": "cancelled", "reply": ""}
            call = message["function_call"]
            name = call["name"]
            try:
                arguments = json.loads(call["arguments"])
            except (TypeError, ValueError):
                arguments = None
            if name not in allowed_tools or not isinstance(arguments, dict):
                output = {"summary": {"error": "Invalid tool name or arguments"}}
            else:
                output = invoke_tool(name, arguments)
            if output.get("result_id"):
                result_id = output["result_id"]
            response = {
                "role": "function",
                "name": name,
                "content": json.dumps(output["summary"], ensure_ascii=False),
            }
            function_id = (message.get("extra") or {}).get("function_id")
            if function_id:
                response["extra"] = {"function_id": function_id}
            conversation.append(response)

    raise RuntimeError("The model exceeded the tool round limit")


def create_model(model_name, api_key):
    from qwen_agent.llm import get_chat_model

    return get_chat_model({
        "model": model_name,
        "model_server": "dashscope",
        "api_key": api_key,
        "generate_cfg": {"enable_thinking": False},
    })

_QUOTE_TOOL = {
    "name": "query_quote",
    "description": (
        "Read the latest stock quote. Use only for a request about the latest "
        "price or quote for one security. Use the exact stock name or six-digit "
        "code given by the user. For a follow-up about the same security, use "
        "the verified prior code. Never infer a code from a name."
    ),
    "parameters": {
        "type": "object",
        "properties": {
            "security": {
                "type": "string",
                "description": "Exact stock name in the request or a six-digit code",
            }
        },
        "required": ["security"],
        "additionalProperties": False,
    },
}


_DRAFT_TOOL = {
    "name": "draft_dual_ma",
    "description": (
        "Preview an existing XTrader dual moving average crossover strategy. "
        "Use only when asked to create a draft. Copy user values exactly. "
        "Use the last verified code when the user refers to the prior stock. "
        "If windows, bar period or buy quantity are missing, omit the tool call. "
        "For this strategy buy on an upward cross and "
        "sell on a downward cross. If the user requests incompatible conditions, "
        "omit the tool call. The sell rule defaults to selling all."
    ),
    "parameters": {
        "type": "object",
        "properties": {
            "security": {"type": "string", "description": "Exact name or code, prior verified code, or a numeric ordinal prefixed with # such as #2 when referring to the second result"},
            "short_window": {"type": "integer"},
            "long_window": {"type": "integer"},
            "bar_period": {"type": "string", "enum": ["1d", "1m"]},
            "ma_type": {"type": "string", "enum": ["sma", "ema"]},
            "buy_value": {"type": "integer"},
            "sell_value": {"type": "integer", "description": "Shares to sell, only if user specified a fixed amount"},
        },
        "required": ["security", "short_window", "long_window", "bar_period", "buy_value"],
        "additionalProperties": False,
    },
}


_SCREEN_TOOL = {
    "name": "screen_stocks",
    "description": (
        "Screen Shanghai and Shenzhen A shares for a breakout above the highest high "
        "of N completed trading days. For follow-ups like exclude ST or sort by volume, "
        "return only changed criteria; the previous executed screen is inherited. "
        "A reply specifying only a volume ratio or breakout period may complete an earlier screen. "
        "Volume ratio is cumulative volume divided by mean daily volume of the prior five "
        "sessions. If the user says high volume without a numeric threshold, set needs_volume_threshold."
    ),
    "parameters": {
        "type": "object",
        "properties": {
            "breakout_days": {"type": "integer", "minimum": 1, "maximum": 60},
            "minimum_volume_ratio": {"type": "number", "exclusiveMinimum": 0},
            "exclude_st": {"type": "boolean"},
            "sort_by_volume_ratio": {"type": "boolean"},
            "needs_volume_threshold": {"type": "boolean"},
        },
        "additionalProperties": False,
    },
}


_POSITION_TOOL = {
    "name": "analyze_positions",
    "description": "Read the selected account's holdings, market value, position weights and unrealized P/L. Do not request account numbers.",
    "parameters": {"type": "object", "properties": {}, "additionalProperties": False},
}


def _strategy_tool(name, description, fields, required):
    properties = {"security": _DRAFT_TOOL["parameters"]["properties"]["security"], **fields}
    return {
        "name": name,
        "description": description + " Preview only. Never infer thresholds or trade size. "
                       "Decimal values are plain strings without units (5% is '5'). "
                       "For a sale use sell_value only for an explicit share count, otherwise require explicit sell_all=true.",
        "parameters": {"type": "object", "properties": properties,
                       "required": ["security", *required], "additionalProperties": False},
    }


_DECIMAL = {"type": "string", "pattern": r"[0-9]+(?:\.[0-9]+)?"}
_EXIT = {"sell_all": {"type": "boolean"}, "sell_value": {"type": "integer", "minimum": 1}}
_PRICE_MODE = {"type": "string", "enum": ["percent", "price"]}
_FIXED = _strategy_tool(
    "draft_take_profit_stop_loss",
    "Fixed take profit and/or stop loss. Supply mode and value for each requested threshold.",
    {**_EXIT, "take_profit_mode": _PRICE_MODE, "take_profit_value": _DECIMAL,
     "stop_loss_mode": _PRICE_MODE, "stop_loss_value": _DECIMAL}, [])
_TRAILING = _strategy_tool(
    "draft_trailing_take_profit",
    "Trailing exit with activation and drawdown. Drawdown is percent or absolute price decrease.",
    {**_EXIT, "activation_mode": _PRICE_MODE, "activation_value": _DECIMAL,
     "drawdown_mode": {"type": "string", "enum": ["percent", "amount"]}, "drawdown_value": _DECIMAL},
    ["activation_mode", "activation_value", "drawdown_mode", "drawdown_value"])
_BREAKOUT = _strategy_tool(
    "draft_price_breakout",
    "Price crossing a fixed price up or down. A buy requires buy_value in shares.",
    {**_EXIT, "direction": {"type": "string", "enum": ["up", "down"]},
     "action": {"type": "string", "enum": ["buy", "sell"]}, "trigger_price": _DECIMAL,
     "buy_value": {"type": "integer", "minimum": 1}}, ["direction", "action", "trigger_price"])


_TOOLS = {tool["name"]: tool for tool in (_QUOTE_TOOL, _DRAFT_TOOL, _SCREEN_TOOL, _POSITION_TOOL, _FIXED, _TRAILING, _BREAKOUT)}
_ORDINAL_QUOTE = re.compile(
    r"(?:请)?(?:帮我)?(?P<verb>再看一下|再看看|再看|再查|查一下|查询|查看|看看|查|看)?"
    r"(?:选股结果中?的?)?(?:第(?P<row>[1-9][0-9]{0,5})(?:只|支|个|条|名)|#(?P<tag>[1-9][0-9]{0,5}))"
    r"(?:股票)?(?P<quote>的?(?:最新行情|行情|最新价|现价|股价|现在多少钱|多少钱))?[？?。]?"
)


def _quote_reference(compact):
    match = _ORDINAL_QUOTE.fullmatch(compact)
    if match and (match["verb"] or match["quote"]):
        return "#" + (match["row"] or match["tag"])
    return None


def _unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("Duplicate tool argument")
        result[key] = value
    return result


def _valid_value(rule, value):
    kind = rule["type"]
    if kind == "string":
        return (isinstance(value, str) and bool(value.strip()) and "\x00" not in value
                and ("pattern" not in rule or re.fullmatch(rule["pattern"], value) is not None)
                and ("enum" not in rule or value in rule["enum"]))
    if kind == "boolean":
        return type(value) is bool
    if kind == "integer" and type(value) is not int:
        return False
    if type(value) not in (int, float) or (type(value) is float and not math.isfinite(value)):
        return False
    return (("minimum" not in rule or value >= rule["minimum"])
            and ("maximum" not in rule or value <= rule["maximum"])
            and ("exclusiveMinimum" not in rule or value > rule["exclusiveMinimum"]))


def _validated_plan(call):
    if not isinstance(call, dict) or not isinstance(call.get("name"), str):
        return ""
    name = call["name"]
    if name not in _TOOLS or not isinstance(call.get("arguments"), str):
        return ""
    try:
        args = json.loads(call["arguments"], object_pairs_hook=_unique_object)
    except (ValueError, RecursionError):
        return ""
    schema = _TOOLS[name]["parameters"]
    if not isinstance(args, dict) or not set(schema.get("required", ())).issubset(args):
        return ""
    rules = schema["properties"]
    if any(key not in rules or not _valid_value(rules[key], value) for key, value in args.items()):
        return ""
    if name in ("draft_take_profit_stop_loss", "draft_trailing_take_profit", "draft_price_breakout"):
        if args.get("action") == "buy":
            if "buy_value" not in args or "sell_value" in args or "sell_all" in args:
                return ""
        elif "buy_value" in args or (args.get("sell_all", False) == ("sell_value" in args)):
            return ""
        if name == "draft_take_profit_stop_loss":
            if not any(k in args for k in ("take_profit_value", "stop_loss_value")):
                return ""
            for prefix in ("take_profit", "stop_loss"):
                if (prefix + "_value" in args) != (prefix + "_mode" in args):
                    return ""
    return json.dumps({"tool": name, "arguments": args}, ensure_ascii=False, allow_nan=False)


def _messages(batch):
    # Qwen-Agent's raw API streams Pydantic Message objects, not plain dicts.
    if not isinstance(batch, list):
        return []
    normalized = []
    for message in batch:
        if callable(getattr(message, "model_dump", None)):
            message = message.model_dump(exclude_none=True)
        if not isinstance(message, dict):
            return []
        normalized.append(message)
    return normalized


def select_tool(model, text, previous_code=""):
    messages = [{
        "role": "system",
        "content": (
            "You route requests to XTrader tools. Use one tool per request. "
            "Only retrieve a quote, screen stocks, analyze the selected account's holdings, or preview dual moving average, fixed take profit/stop loss, trailing take profit or price breakout strategies. "
            "Use the exact security name or code given by the user. For a screen result ordinal use #N, e.g. #2 for 第二只. "
            "Never execute orders or activate a strategy. "
            "If a request is unclear, unsupported, or lacks required parameters, omit tool calls."
        ),
    }]
    if previous_code:
        messages[0]["content"] += f" Last verified security in this conversation: {previous_code}."
    messages.append({"role": "user", "content": text})

    responses = []
    for responses in model.chat(messages=messages, functions=list(_TOOLS.values()), stream=True):
        pass

    responses = _messages(responses)
    calls = [m["function_call"] for m in responses if m.get("function_call") is not None]
    return _validated_plan(calls[0]) if len(calls) == 1 else ""


def plan_turn(model_name, api_key, text, previous_code):
    # Only the host can resolve an ordinal against the current user's result ID.
    compact = re.sub(r"\s+", "", text)
    reference = _quote_reference(compact)
    if reference:
        return json.dumps({"tool": "query_quote", "arguments": {"security": reference}})

    if re.fullmatch(r"[0-9]{6}", previous_code or "") and re.fullmatch(
        r"(?:查|看)?(?:刚才那只|上一只|它)的?(?:最新行情|行情|最新价|现价|股价|现在多少钱|多少钱)[？?。]?", compact
    ):
        return json.dumps({"tool": "query_quote", "arguments": {"security": previous_code}})

    from qwen_agent.llm import get_chat_model

    model = get_chat_model({
        "model_type": "oai",
        "model": model_name,
        "model_server": "https://dashscope.aliyuncs.com/compatible-mode/v1",
        "api_key": api_key,
        "generate_cfg": {
            "use_raw_api": True,
            "max_retries": 0,
            "request_timeout": 5,
            "max_tokens": 256,
            "extra_body": {"enable_thinking": False},
        },
    })
    return select_tool(model, text, previous_code)
