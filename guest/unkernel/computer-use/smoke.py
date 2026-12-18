#!/usr/bin/env python3
"""Smoke-test MCP-JS, the desktop browser, and desktop-local execution."""
import argparse
import asyncio
import contextlib
import json
import re
import urllib.request


@contextlib.asynccontextmanager
async def stdio_transport(command):
    proc = await asyncio.create_subprocess_exec(
        *command, stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
        limit=4 * 1024 * 1024,
    )
    async def exchange(message):
        proc.stdin.write(json.dumps(message).encode() + b"\n")
        await proc.stdin.drain()
        while "id" in message:
            line = await asyncio.wait_for(proc.stdout.readline(), timeout=75)
            if not line:
                raise RuntimeError(f"Stream closed during {message['method']}")
            response = json.loads(line)
            if response.get("id") == message["id"]:
                return response

    try:
        yield exchange
    finally:
        proc.stdin.close()
        try:
            await asyncio.wait_for(proc.wait(), timeout=4)
        except TimeoutError:
            with contextlib.suppress(ProcessLookupError):
                proc.kill()
            await proc.wait()


def http_transport(url):
    headers = {
        "Accept": "application/json, text/event-stream",
        "Content-Type": "application/json",
    }

    def request(message):
        req = urllib.request.Request(url, data=json.dumps(message).encode(), headers=headers)
        with urllib.request.urlopen(req, timeout=75) as response:
            if session := response.headers.get("Mcp-Session-Id"):
                headers["Mcp-Session-Id"] = session
            if "id" not in message:
                return None
            if response.headers.get_content_type() == "text/event-stream":
                data = []
                for line in response:
                    if line.startswith(b"data:"):
                        data.append(line[5:].strip())
                    elif not line.strip() and data:
                        payload = b"\n".join(data)
                        data.clear()
                        if not payload:
                            continue
                        result = json.loads(payload)
                        if result.get("id") == message["id"]:
                            break
                else:
                    raise RuntimeError(f"Event stream closed during {message['method']}")
            else:
                result = json.load(response)
            if message["method"] == "initialize" and "result" in result:
                headers["MCP-Protocol-Version"] = result["result"]["protocolVersion"]
            return result

    async def exchange(message):
        return await asyncio.to_thread(request, message)

    return exchange


async def smoke(exchange, desktop=False, unkernel=True, mcp_only=False, direct=False):
    seq = 0

    async def send(method, params, request=True):
        nonlocal seq
        seq += 1
        message = {"jsonrpc": "2.0", "method": method, "params": params}
        if request:
            message["id"] = seq
        response = await exchange(message)
        if not request:
            return None
        if "error" in response:
            raise RuntimeError(response["error"])
        result = response["result"]
        if result.get("isError"):
            raise RuntimeError(result)
        return result

    await send("initialize", {"protocolVersion": "2025-03-26",
        "capabilities": {}, "clientInfo": {"name": "nix-desktop-smoke", "version": "1"}})
    await send("notifications/initialized", {}, False)
    tools = await send("tools/list", {})
    names = {tool["name"] for tool in tools["tools"]}
    if direct:
        assert {"browser_browser_execute", "browser_desktop_execute", "exec_exec", "exec_stream_logs"} <= names, names
        assert "run_js" not in names and not any(name.startswith("runjs__") for name in names), names
        await smoke_direct(send, desktop, mcp_only)
        return
    assert "run_js" in names
    assert not any(name.startswith("runjs__") for name in names), names

    async def run_js(code, timeout=None):
        arguments = {"code": code}
        if timeout is not None:
            arguments["execution_timeout_secs"] = timeout
        result = await send("tools/call", {"name": "run_js", "arguments": arguments})
        return json.loads(result["content"][0]["text"])["output"]

    available = set(json.loads(await run_js(r"""
console.log(JSON.stringify(mcp.listTools().map(({server, name}) => server + "." + name)));
""")))
    assert {"browser.browser_execute", "exec.exec", "exec.stream_logs"} <= available, available
    assert "browser.desktop_execute" in available, available

    storage = await run_js(r"""
const path = `/data/.computer-use-smoke-${Date.now()}-${Math.random().toString(36).slice(2)}`;
await fs.writeFile(path, "computer-use-state-ok");
try {
  if (await fs.readFile(path, "utf8") !== "computer-use-state-ok") throw Error("State read failed");
} finally {
  await fs.unlink(path);
}
console.log("Computer Use Nix state verified");
""")
    assert "Computer Use Nix state verified" in storage, storage

    if mcp_only:
        print("MCP initialization, tool discovery and run_js guest storage round trip passed.")
        return

    browser_code = r"""
const r = await mcp.callTool("browser","browser_execute",{
  tab:"virland-smoke",
  operations:[
    {type:"navigate",params:{url:"about:blank"}},
    {type:"setContent",params:{html:"<!doctype html><title>Computer Use Browser Smoke</title><h1>Computer Use Browser Smoke</h1>"}},
    {type:"evaluate",params:{script:"document.title"}}
  ], close:CLOSE_TAB
});
if (r.isError || !JSON.stringify(r).includes("Computer Use Browser Smoke")) throw Error(JSON.stringify(r));
console.log("Computer Use Nix browser verified");
""".replace("CLOSE_TAB", json.dumps(desktop))
    browser = await run_js(browser_code, timeout=68 if unkernel else None)
    if unkernel and "Computer Use Nix browser verified" not in browser:
        # The first call may start Chromium after the MCP upstream deadline.
        browser = await run_js(browser_code, timeout=68)
    assert "Computer Use Nix browser verified" in browser, browser
    screenshot = await run_js(r"""
const r = await mcp.callTool("browser", "desktop_execute", {
  operations: [{type: "screen.width"}, {type: "screen.height"}, {type: "screen.grab"}]
});
if (r.isError || !r.content?.some(c => c.type === "image" && c.data?.startsWith("iVBOR"))) {
  throw Error("The desktop did not return a PNG");
}
console.log("Computer Use Nix desktop verified");
""")
    assert "Computer Use Nix desktop verified" in screenshot, screenshot
    display_check = 'test "$DISPLAY" = :99' if desktop else 'test -n "$WAYLAND_DISPLAY" && htop --version'
    start = await run_js(r"""
const r = await mcp.callTool("exec","exec",{
  bin:"/bin/sh",args:["-c",CHECK_COMMAND], timeout:10
});
if (r.isError) throw Error(JSON.stringify(r));
const data = r.structuredContent || JSON.parse(r.content[0].text);
if (!data.id) throw Error("No execution ID: " + JSON.stringify(r));
console.log("desktop-id:" + data.id);
""".replace("CHECK_COMMAND", json.dumps(display_check + ' && printf desktop-exec-ok')))
    job = re.search(r"desktop-id:([a-zA-Z0-9-]+)", start)
    assert job, start
    for _ in range(20):
        status = await run_js(
            'const r = await mcp.callTool("exec","stream_logs",{id:'
            + json.dumps(job[1])
            + ',offset:0}); if (r.isError) throw Error(JSON.stringify(r)); console.log(JSON.stringify(r));'
        )
        if "completed:0" in status and "desktop-exec-ok" in status:
            break
        await asyncio.sleep(0.25)
    else:
        raise RuntimeError("No successful command in the guest graphical session")
    checks = "MCP, persistent storage, Chromium and guest exec"
    checks += ", including an XFCE screenshot" if desktop else ", including a Wayland window screenshot"
    print(checks + " passed.")


async def smoke_direct(send, desktop, mcp_only):
    async def call(name, arguments):
        return await send("tools/call", {"name": name, "arguments": arguments})

    # The native exec tool, not JavaScript, performs the storage round trip.
    command = r'''set -eu
file=$(mktemp /data/.virland-direct-smoke.XXXXXX)
trap 'rm -f "$file"' EXIT
printf direct-storage-ok > "$file"
test "$(cat "$file")" = direct-storage-ok
printf direct-storage-ok
'''
    result = await call("exec_exec", {"bin": "/bin/sh", "args": ["-c", command], "timeout": 10})
    job = result.get("structuredContent") or json.loads(result["content"][0]["text"])
    assert job.get("id"), result
    for _ in range(40):
        status = json.dumps(await call("exec_stream_logs", {"id": job["id"], "offset": 0}))
        if "completed:0" in status and "direct-storage-ok" in status:
            break
        await asyncio.sleep(0.25)
    else:
        raise RuntimeError("Direct exec did not complete the guest storage round trip")
    if not mcp_only:
        result = await call("browser_browser_execute", {
            "tab": "virland-direct-smoke", "close": desktop,
            "operations": [
                {"type": "navigate", "params": {"url": "about:blank"}},
                {"type": "setContent", "params": {"html": "<title>Virland Direct Smoke</title>"}},
                {"type": "evaluate", "params": {"script": "document.title"}},
            ],
        })
        assert "Virland Direct Smoke" in json.dumps(result), result
        result = await call("browser_desktop_execute", {"operations": [
            {"type": "screen.width"}, {"type": "screen.height"}, {"type": "screen.grab"},
        ]})
        assert any(c["type"] == "image" and c.get("data", "").startswith("iVBOR") for c in result["content"]), result
    print("Direct MCP discovery and native exec storage round trip passed" +
          ("." if mcp_only else ", including browser and desktop image results."))


async def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mcp-only", action="store_true", help="stop after guest storage round trip")
    parser.add_argument("--direct", action="store_true", help="exercise downstream tools without run_js (use a /direct/mcp URL)")
    parser.add_argument("--url", help="Streamable HTTP MCP endpoint")
    parser.add_argument("--desktop", action="store_true", help="check the XFCE screenshot and X11 environment")
    parser.add_argument("command", nargs=argparse.REMAINDER, help="stdio MCP command")
    args = parser.parse_args()
    if args.command:
        if args.url:
            parser.error("--url and a stdio command are mutually exclusive")
        async with stdio_transport(args.command) as exchange:
            await smoke(exchange, desktop=True, unkernel=False, mcp_only=args.mcp_only, direct=args.direct)
    else:
        url = args.url or "http://127.0.0.1:8080/mcp"
        await smoke(http_transport(url), desktop=args.desktop or not args.url, mcp_only=args.mcp_only, direct=args.direct)


if __name__ == "__main__":
    asyncio.run(main())
