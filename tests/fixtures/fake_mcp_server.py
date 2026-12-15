#!/usr/bin/env python3
"""A minimal MCP stdio server for the plugin tests: paginated tools/list,
text/image/error results, recorded cancellations, a list_changed on reload."""
import base64
import json
import sys
import threading
import time

# A 1x1 transparent PNG.
PNG_1PX_B64 = ("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4"
               "2mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==")

_out_lock = threading.Lock()
_cancelled = []  # (requestId, reason) of the notifications/cancelled seen
_version = 1     # bumps on "reload"; tools/list changes with it


def send(msg):
    line = json.dumps(msg) + "\n"
    with _out_lock:
        sys.stdout.write(line)
        sys.stdout.flush()


def result(msg_id, content, is_error=False):
    res = {"content": content}
    if is_error:
        res["isError"] = True
    send({"jsonrpc": "2.0", "id": msg_id, "result": res})


def tools_list(params, msg_id):
    cursor = params.get("cursor", "")
    if cursor == "":
        page = [{"name": "echo", "description": "Echo the message",
                 "inputSchema": {"type": "object"}}]
        if _version >= 2:
            # One page, now with the extra tools.
            page.append({"name": "screenshot", "description": "Take a screenshot",
                         "inputSchema": {"type": "object"}})
            page.append({"name": "extra", "description": "Appears after a reload",
                         "inputSchema": {"type": "object"}})
            send({"jsonrpc": "2.0", "id": msg_id, "result": {"tools": page}})
        else:
            send({"jsonrpc": "2.0", "id": msg_id,
                  "result": {"tools": page, "nextCursor": "page2"}})
    else:
        send({"jsonrpc": "2.0", "id": msg_id,
              "result": {"tools": [{"name": "screenshot",
                                    "description": "Take a screenshot",
                                    "inputSchema": {"type": "object"}}]}})


def tool_call(params, msg_id):
    global _version
    name = params.get("name", "")
    args = params.get("arguments", {})
    if name == "echo":
        result(msg_id, [{"type": "text", "text": "echo: " + str(args.get("msg", ""))}])
    elif name == "screenshot":
        result(msg_id, [{"type": "image", "mimeType": "image/png", "data": PNG_1PX_B64}])
    elif name == "boom":
        result(msg_id, [{"type": "text", "text": "kaboom"}], is_error=True)
    elif name == "reload":
        result(msg_id, [{"type": "text", "text": "reloaded"}])
        _version += 1
        send({"jsonrpc": "2.0", "method": "notifications/tools/list_changed"})
    elif name == "last_cancelled":
        if _cancelled:
            req_id, reason = _cancelled[-1]
            result(msg_id, [{"type": "text",
                             "text": "cancelled %s: %s" % (req_id, reason)}])
        else:
            result(msg_id, [{"type": "text", "text": "none"}])
    elif name == "slow":
        # Answer from a thread after a long delay, so the main loop keeps
        # reading stdin and can see the cancellation notification.
        def work():
            time.sleep(30)
            result(msg_id, [{"type": "text", "text": "slow done"}])
        threading.Thread(target=work, daemon=True).start()
    else:
        send({"jsonrpc": "2.0", "id": msg_id,
              "error": {"code": -32601, "message": "unknown tool: " + name}})


def main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except ValueError:
            continue
        method = msg.get("method", "")
        msg_id = msg.get("id")
        params = msg.get("params", {})
        if method == "initialize":
            send({"jsonrpc": "2.0", "id": msg_id, "result": {
                "protocolVersion": "2025-06-18",
                "capabilities": {"tools": {"listChanged": True}},
                "serverInfo": {"name": "fake-mcp-server", "version": "1.0"}}})
        elif method == "notifications/initialized":
            pass
        elif method == "notifications/cancelled":
            _cancelled.append((params.get("requestId"), params.get("reason", "")))
        elif method == "tools/list":
            tools_list(params, msg_id)
        elif method == "tools/call":
            tool_call(params, msg_id)
        elif "id" in msg:
            # A request we do not know: answer so the client does not wait.
            send({"jsonrpc": "2.0", "id": msg_id,
                  "error": {"code": -32601, "message": "unsupported"}})


if __name__ == "__main__":
    main()
