"""Synchronous model entry point for the embedded Python worker thread."""

import json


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
        "Only this built-in strategy is available: buy on an upward cross and "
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


def select_tool(model, text, previous_code=""):
    messages = [{
        "role": "system",
        "content": (
            "You route requests to XTrader tools. Use one tool per request. "
            "Only retrieve a quote, screen stocks, analyze the selected account's holdings, or prepare a dual moving average strategy preview. "
            "Use the exact security name or code given by the user. "
            "Never execute orders or activate a strategy. "
            "If a request is unclear, unsupported, or lacks required parameters, omit tool calls."
        ),
    }]
    if previous_code:
        messages[0]["content"] += f" Last verified security in this conversation: {previous_code}."
    messages.append({"role": "user", "content": text})

    responses = []
    for responses in model.chat(messages=messages, functions=[_QUOTE_TOOL, _DRAFT_TOOL, _SCREEN_TOOL, _POSITION_TOOL], stream=True):
        pass

    calls = [message["function_call"] for message in responses if message.get("function_call")]
    if len(calls) != 1:
        return ""
    call = calls[0]
    name = call["name"]
    if name not in ("query_quote", "draft_dual_ma", "screen_stocks", "analyze_positions"):
        return ""
    try:
        arguments = json.loads(call["arguments"])
    except (TypeError, ValueError):
        return ""
    if not isinstance(arguments, dict):
        return ""
    return json.dumps({"tool": name, "arguments": arguments}, ensure_ascii=False)


def plan_turn(model_name, api_key, text, previous_code):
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
