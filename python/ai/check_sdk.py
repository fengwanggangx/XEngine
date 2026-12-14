"""Run in a separate process with production dependencies. All network access is blocked."""
import sys


def deny_network(event, args):
    if event in ("socket.connect", "socket.getaddrinfo", "socket.sendto"):
        raise RuntimeError("SDK validation must not access the network")


if __name__ == "__main__":
    sys.addaudithook(deny_network)
    import json
    from unittest.mock import patch

    from openai.resources.chat.completions import Completions
    from openai.types.chat import ChatCompletionChunk

    import agent

    def stream(**options):
        assert options["stream"] and options["timeout"] == 5
        assert {tool["function"]["name"] for tool in options["tools"]} == set(agent._TOOLS)
        for index, args in enumerate(['{"security":', '"600519"}']):
            fn = {"arguments": args}
            if index == 0:
                fn["name"] = "query_quote"
            call = {"index": 0, "id": "call_1", "type": "function", "function": fn}
            delta = {"role": "assistant", "tool_calls": [call]}
            yield ChatCompletionChunk(id="test", model="qwen-plus", created=1, object="chat.completion.chunk",
                                      choices=[{"index": 0, "delta": delta, "finish_reason": None}])

    with patch.object(Completions, "create", side_effect=stream) as create:
        plan = agent.plan_turn("qwen-plus", "offline", "600519 最新价", "")
        create.assert_called_once()
        assert json.loads(plan) == {"tool": "query_quote", "arguments": {"security": "600519"}}
    print("Qwen-Agent streaming tool check passed")
