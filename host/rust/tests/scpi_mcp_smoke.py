"""Exercise the MCP binary over stdio against usbscpi_daemon and USBTMC."""
import argparse
from contextlib import contextmanager
import json
from pathlib import Path
import select
import socket
import subprocess
import tempfile


class Client:
    def __init__(self, process):
        self.process = process
        self.next_id = 0
        self.buffer = bytearray()
        self.request("initialize", {
            "protocolVersion": "2025-11-25",
            "capabilities": {},
            "clientInfo": {"name": "scpi-mcp-smoke", "version": "1"},
        })
        self.send("notifications/initialized", {})

    def send(self, method, params, request_id=None):
        message = {"jsonrpc": "2.0", "method": method, "params": params}
        if request_id is not None:
            message["id"] = request_id
        self.process.stdin.write(json.dumps(message).encode() + b"\n")
        self.process.stdin.flush()

    def request(self, method, params):
        self.next_id += 1
        self.send(method, params, self.next_id)
        return self.response(self.next_id)

    def response(self, request_id):
        while b"\n" not in self.buffer:
            assert select.select([self.process.stdout], [], [], 7)[0], "no MCP reply"
            chunk = self.process.stdout.read(4096)
            assert chunk, "MCP process closed its stdout"
            self.buffer.extend(chunk)
        data, _, self.buffer = self.buffer.partition(b"\n")
        reply = json.loads(data)
        assert reply.get("id") == request_id, reply
        return reply

    def call(self, name, error=None, **args):
        reply = self.request("tools/call", {"name": name, "arguments": args})
        assert "result" in reply, reply
        result = reply["result"]
        value = result["structuredContent"]
        if error:
            assert result["isError"] and value["code"] == error, reply
            return
        assert not result.get("isError"), reply
        return value.get("result", value)


@contextmanager
def client(binary, config):
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "devices.toml"
        path.write_text(config, encoding="utf-8")
        with subprocess.Popen(
            [binary, "--config", str(path)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0,
        ) as process:
            try:
                yield Client(process)
                process.stdin.close()
                assert process.wait(timeout=7) == 0
            finally:
                if process.poll() is None:
                    process.kill()


def demo_config(port, write=False):
    return f"""
[devices.demo]
transport = "tcp"
endpoint = "localhost:{port}"
expected_model = "tcp-demo"
expected_serial = "0001"
gpio_pins = [2]
allow_gpio_write = {str(write).lower()}
"""


def cli_identity(cli, target):
    return subprocess.check_output([cli, "-d", target, "send", "*IDN?"], text=True, timeout=7).strip()


def daemon_smoke(args):
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]

    with subprocess.Popen([args.daemon, "127.0.0.1", str(port)], stdout=subprocess.PIPE) as daemon:
        try:
            assert select.select([daemon.stdout], [], [], 5)[0], "daemon did not start"
            assert b"listening" in daemon.stdout.readline()
            with client(args.mcp, demo_config(port)) as rpc:
                tools = rpc.request("tools/list", {})["result"]["tools"]
                assert {tool["name"] for tool in tools} == {
                    "list_devices", "get_device_info", "read_gpio", "set_gpio", "read_led", "set_led",
                }
                assert rpc.call("list_devices")["devices"] == [{"device": "demo", "transport": "tcp"}]
                info = rpc.call("get_device_info", device="demo")
                assert info["identity"].split(",")[1:3] == ["tcp-demo", "0001"], info
                assert info["scpi_capabilities"]["protocol_version"] == 1, info
                assert info["available_operations"] == [{"tool": "read_gpio", "indices": [2]}], info
                rpc.call("set_gpio", device="demo", pin=2, value=True, error="permission_denied")
                rpc.call("read_gpio", device="demo", pin=3, error="permission_denied")
                assert rpc.call("read_gpio", device="demo", pin=2)["value"] is False

            with client(args.mcp, demo_config(port, write=True)) as rpc:
                assert rpc.call("set_gpio", device="demo", pin=2, value=True)["value"] is True
                assert rpc.call("read_gpio", device="demo", pin=2)["value"] is True
                assert "tcp-demo" in cli_identity(args.cli, f"tcp://127.0.0.1:{port}")
                assert rpc.call("set_gpio", device="demo", pin=2, value=False)["value"] is False
        finally:
            daemon.terminate()
            daemon.wait(timeout=7)

    with client(args.mcp, demo_config(port)) as rpc:
        rpc.call("get_device_info", device="demo", error="transport_failure")
    print("PASS: MCP discovery, capability metadata, GPIO policy, verified control and CLI reconnect")


@contextmanager
def scripted_device():
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(7)
        yield listener, demo_config(listener.getsockname()[1], write=True)


def exchange(device, source, command, response):
    assert source.readline() == command + b"\n", f"expected {command!r}"
    if response:
        device.sendall(response)


def descriptor_reply(text):
    payload = text.encode()
    length = str(len(payload)).encode()
    return b"#" + str(len(length)).encode() + length + payload + b"\n0,\"No error\"\n"


def failure_smoke(args):
    read_desc = "CMD GPIO? kind=query param=pin:u32:req returns=u32\n"
    write_desc = "CMD GPIO kind=command param=pin:u32:req param=value:bool:req returns=none\n"
    idn = b"IoTSploit,tcp-demo,0001,0.1.0\n"
    caps = b"*CLS;SYSTem:CAPabilities?;:SYSTem:ERRor?"
    desc = b"*CLS;SYSTem:HELP:DESCription?;:SYSTem:ERRor?"
    no_error = b'0,"No error"\n'

    with scripted_device() as (listener, config), client(args.mcp, config) as rpc:
        # A denied call finishes even though the listening socket never answers SCPI.
        rpc.call("set_gpio", device="demo", pin=3, value=True, error="permission_denied")
        assert not select.select([listener], [], [], 0)[0], "invalid input opened a device"

        rpc.send("tools/call", {"name": "get_device_info", "arguments": {"device": "demo"}}, 100)
        with listener.accept()[0] as device, device.makefile("rb") as source:
            device.settimeout(7)
            exchange(device, source, b"*IDN?", idn)
            exchange(device, source, caps, b'-113,"Undefined header"\n')
            exchange(device, source, b"SYSTem:ERRor?", no_error)
            exchange(device, source, desc, descriptor_reply(read_desc))
        info = rpc.response(100)["result"]["structuredContent"]["result"]
        assert info["scpi_capabilities"] is None, info
        assert info["available_operations"] == [{"tool": "read_gpio", "indices": [2]}], info

        setting = {"name": "set_gpio", "arguments": {"device": "demo", "pin": 2, "value": True}}
        rpc.send("tools/call", setting, 101)
        with listener.accept()[0] as device, device.makefile("rb") as source:
            device.settimeout(7)
            # Keep the first call active and verify an overlapping call opens no connection.
            assert source.readline() == b"*IDN?\n"
            rpc.call("get_device_info", device="demo", error="busy")
            assert not select.select([listener], [], [], 0)[0], "overlapping call opened a device"
            device.sendall(idn)
            exchange(device, source, desc, descriptor_reply(read_desc))
            assert source.readline() == b"", "missing descriptor command dispatched a write"
        result = rpc.response(101)["result"]
        assert result["isError"] and result["structuredContent"]["code"] == "unsupported_operation", result

        rpc.send("tools/call", setting, 102)
        with listener.accept()[0] as device, device.makefile("rb") as source:
            device.settimeout(7)
            exchange(device, source, b"*IDN?", idn)
            exchange(device, source, desc, descriptor_reply(read_desc + write_desc))
            exchange(device, source, b"*CLS;GPIO 2,1;:SYSTem:ERRor?", no_error)
            exchange(device, source, b"*CLS;GPIO? 2;:SYSTem:ERRor?", None)
        result = rpc.response(102)["result"]
        assert result["isError"] and result["structuredContent"]["code"] == "write_outcome_unknown", result
        assert not select.select([listener], [], [], 0)[0], "ambiguous write opened another connection"
    print("PASS: MCP wire checks for missing capabilities, descriptor policy, busy target and lost readback")


def board_smoke(args):
    identity = cli_identity(args.cli, args.board)
    vendor, model, serial, _ = identity.split(",")
    assert vendor == "IoTSploit" and model == "STM32F4-Disco", identity
    config = f"""
[devices.bench]
transport = "usbtmc"
endpoint = {json.dumps(args.board)}
expected_model = "STM32F4-Disco"
expected_serial = {json.dumps(serial)}
led_indices = [0]
allow_led_write = true
"""
    with client(args.mcp, config) as rpc:
        info = rpc.call("get_device_info", device="bench")
        assert info["identity"] == identity, info
        assert {row["tool"] for row in info["available_operations"]} == {"read_led", "set_led"}, info
        initial = rpc.call("read_led", device="bench", led=0)["value"]
        try:
            assert rpc.call("set_led", device="bench", led=0, on=not initial)["value"] is not initial
            assert cli_identity(args.cli, args.board) == identity
        finally:
            assert rpc.call("set_led", device="bench", led=0, on=initial)["value"] is initial
        assert rpc.call("read_led", device="bench", led=0)["value"] is initial
    print("PASS: STM32F4 Discovery USBTMC identity, LED set and SCPI readback, restore and CLI access")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mcp", required=True)
    parser.add_argument("--cli", required=True)
    parser.add_argument("--daemon", required=True)
    parser.add_argument("--board", help="optionally exercise and restore the green LED on this USBTMC device node")
    args = parser.parse_args()
    daemon_smoke(args)
    failure_smoke(args)
    if args.board:
        board_smoke(args)
