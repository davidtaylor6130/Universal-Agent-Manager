#!/usr/bin/env python3
"""The native runner service must survive bridges that close first and requests it cannot answer, keep its descriptors out of the processes it starts, keep saved output through a cleaned temporary folder, outlast a handle shortage, and never hang on a socket nobody serves."""
import argparse
import base64
import json
import os
import pathlib
import resource
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time


def listening(path):
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as probe:
            probe.connect(path)
        return True
    except OSError:
        return False


def check_sockets_close_on_exec(pid):
    """Provider processes must not inherit the listener: one that outlives the service keeps its socket looking alive."""
    sockets = 0
    for fd in pathlib.Path(f"/proc/{pid}/fd").iterdir():
        try:
            if not str(fd.readlink()).startswith("socket:"):
                continue
            flags = next(line for line in (pathlib.Path(f"/proc/{pid}/fdinfo") / fd.name).read_text().splitlines()
                         if line.startswith("flags:"))
        except OSError:
            continue
        sockets += 1
        assert int(flags.split()[1], 8) & 0o2000000, f"Runner service socket fd {fd.name} is inherited by child processes."
    assert sockets > 0, "Runner service has no open sockets to check."


def check_started_processes_hold_only_standard_streams(service, runner, path, workspace):
    """A process holding anything of the service's outlives it badly: its listener keeps accepting, and another session's input pipe never ends."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as bridge, bridge.makefile("rb") as replies:
        bridge.connect(path)

        def request(kind, session, **fields):
            body = json.dumps({"id": kind, "type": kind, "sessionId": session, "controlToken": "token", **fields}).encode()
            bridge.sendall(struct.pack(">I", len(body)) + body)
            reply = json.loads(replies.read(struct.unpack(">I", replies.read(4))[0]))
            assert reply.get("ok"), f"{kind} failed: {reply}"

        request("process.start", "holder", cwd=workspace, argv=["/bin/cat"])
        request("process.write", "holder", dataBase64="eA==")  # The service now holds its own writer on this input pipe.
        request("process.start", "later", cwd=workspace, argv=["/bin/sleep", "30"])
        children = []
        for entry in pathlib.Path("/proc").iterdir():
            try:
                if entry.name.isdigit() and (entry / "stat").read_text().rsplit(")", 1)[1].split()[1] == str(service.pid):
                    children.append(int(entry.name))
            except OSError:  # A process that ended while /proc was being read.
                continue
        assert len(children) == 2, f"Expected the two started processes, found {children}."
        deadline = time.monotonic() + 10
        for child in children:
            while os.readlink(f"/proc/{child}/exe") == str(runner):  # Not yet replaced by the started program.
                assert time.monotonic() < deadline, "A started process never ran its program."
                time.sleep(0.01)
            # Right after exec the dynamic loader briefly holds library files open (fd 3 upward); an inherited
            # descriptor never closes, so wait for the program to settle and fail only if one stays.
            while (held := sorted(int(name) for name in os.listdir(f"/proc/{child}/fd"))) != [0, 1, 2]:
                assert time.monotonic() < deadline, f"A started process inherited runner descriptors: {held}."
                time.sleep(0.01)
        for session in ("holder", "later"):
            request("process.stop", session)
            request("process.remove", session)


def check_bad_requests_keep_other_sessions(service, path, workspace):
    """A request that cannot be read, handled or answered gets an error for that request; it costs neither its own connection nor another session's process."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as owner, owner.makefile("rb") as owner_replies, \
            socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as other, other.makefile("rb") as other_replies:
        def exchange(bridge, replies, **message):
            body = json.dumps(message).encode()
            bridge.sendall(struct.pack(">I", len(body)) + body)
            header = replies.read(4)
            assert len(header) == 4, f"The helper closed the connection on {message} (exit {service.poll()})."
            return json.loads(replies.read(struct.unpack(">I", header)[0]))

        def owned(kind, session="owner", **fields):
            reply = exchange(owner, owner_replies, id=kind, type=kind, sessionId=session, controlToken="token", **fields)
            assert reply.get("ok"), f"{kind} failed: {reply}"
            return reply["result"]

        def refused(code, **message):
            reply = exchange(other, other_replies, **message)
            assert not reply["ok"] and reply["error"]["code"] == code and reply["error"]["message"], f"{message}: {reply}"
            assert reply["id"] == (message["id"] if isinstance(message["id"], str) else None), reply

        owner.connect(path)
        other.connect(path)
        owned("process.start", cwd=workspace, argv=["/bin/cat"])

        os.symlink("loop", os.path.join(workspace, "loop"))
        with open(os.fsencode(workspace) + b"/caf\xe9.txt", "w") as file:
            file.write("text")
        os.symlink(b"caf\xe9.txt", os.path.join(workspace, "link.txt"))
        refused("invalid_request", id="type-number", type=5)
        refused("request_failed", id=5, type="service.shutdown")
        refused("unsendable_response", id="linked-name", type="workspace.file.read", workspace=workspace, path="link.txt")
        start = dict(id="start", type="process.start", sessionId="retry", controlToken="token", argv=["/bin/cat"])
        refused("start_failed", cwd=os.path.join(workspace, "loop"), **start)  # A folder the system cannot open at all.
        assert exchange(other, other_replies, cwd=workspace, **start)["ok"], "A failed start kept its session."
        refused("request_failed", id="stop", type="process.stop", sessionId="retry", controlToken="token", graceful="yes")

        # Both processes still run and are still read.
        for session in ("owner", "retry"):
            owned("process.write", session, dataBase64="YWxpdmUK")
            deadline = time.monotonic() + 10
            while base64.b64decode(owned("process.poll", session)["stdoutBase64"]) != b"alive\n":
                assert time.monotonic() < deadline, f"The process of {session} was no longer read."
                time.sleep(0.02)
            owned("process.stop", session)
            owned("process.remove", session)


# Makes setenv fatal in a forked child that has not reached exec yet. Such a child of the multithreaded service can
# wait forever on the environment lock another thread held at fork, piling up as `uam-runner start` processes (#871).
FORKED_SETENV_SHIM = r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
static int forked;
static void mark(void) { forked = 1; }
__attribute__((constructor)) static void install(void) { pthread_atfork(0, 0, mark); }
int setenv(const char* name, const char* value, int overwrite)
{
    if (forked) _exit(99);
    return ((int (*)(const char*, const char*, int))dlsym(RTLD_NEXT, "setenv"))(name, value, overwrite);
}
"""


def check_children_reach_exec_safely(runner, directory):
    """A started process gets its environment without the child calling setenv between fork and exec."""
    compiler = shutil.which("cc")
    if compiler is None:
        print("SKIP: no C compiler for the fork-safety check")
        return
    source, shim, path = directory / "forked-setenv.c", directory / "forked-setenv.so", str(directory / "f.sock")
    source.write_text(FORKED_SETENV_SHIM)
    subprocess.run([compiler, "-shared", "-fPIC", "-o", str(shim), str(source), "-ldl", "-lpthread"], check=True)
    service = subprocess.Popen([str(runner), "serve", "--socket", path], stdin=subprocess.DEVNULL,
                               env={**os.environ, "LD_PRELOAD": str(shim)})
    try:
        deadline = time.monotonic() + 10
        while not listening(path):
            assert service.poll() is None and time.monotonic() < deadline, "Runner service did not start."
            time.sleep(0.01)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as bridge, bridge.makefile("rb") as replies:
            bridge.connect(path)

            def request(kind, **fields):
                body = json.dumps({"id": kind, "type": kind, "sessionId": "fork", "controlToken": "token", **fields}).encode()
                bridge.sendall(struct.pack(">I", len(body)) + body)
                reply = json.loads(replies.read(struct.unpack(">I", replies.read(4))[0]))
                assert reply.get("ok"), f"{kind} failed: {reply}"
                return reply.get("result")

            # The override reaches the program, which proves the environment was applied, not skipped.
            request("process.start", cwd=str(directory), argv=["/bin/sh", "-c", 'printf "%s" "$UAM_FORK_CHECK"'],
                    environment={"UAM_FORK_CHECK": "ran"})
            output = b""
            while (poll := request("process.poll"))["running"]:
                output += base64.b64decode(poll["stdoutBase64"])
                assert time.monotonic() < deadline + 10, "The started process never finished."
                time.sleep(0.02)
            output += base64.b64decode(poll["stdoutBase64"])
            assert output == b"ran", f"The started process did not run with its environment (exit {poll.get('exitCode')})."
            request("process.remove")
        assert subprocess.run([str(runner), "stop", "--socket", path], timeout=15).returncode == 0
        service.wait(timeout=15)
    finally:
        if service.poll() is None:
            service.kill()
            service.wait()


# Refuses new threads while the file named by UAM_NO_THREADS exists, as a host at its thread limit does.
THREAD_LIMIT_SHIM = r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
int pthread_create(pthread_t* thread, const pthread_attr_t* attributes, void* (*run)(void*), void* argument)
{
    const char* limit = getenv("UAM_NO_THREADS");
    if (limit && access(limit, F_OK) == 0) return EAGAIN;
    return ((int (*)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*))dlsym(RTLD_NEXT, "pthread_create"))(thread, attributes, run, argument);
}
"""


def check_thread_limit_keeps_sessions(runner, directory):
    """At the host's thread limit a new bridge or process start fails by itself, and works again afterwards."""
    compiler = shutil.which("cc")
    if compiler is None:
        print("SKIP: no C compiler for the thread-limit check")
        return
    source, shim, path, limit = directory / "threads.c", directory / "threads.so", str(directory / "t.sock"), directory / "limit"
    source.write_text(THREAD_LIMIT_SHIM)
    subprocess.run([compiler, "-shared", "-fPIC", "-o", str(shim), str(source), "-ldl", "-lpthread"], check=True)
    service = subprocess.Popen([str(runner), "serve", "--socket", path], stdin=subprocess.DEVNULL,
                               env={**os.environ, "LD_PRELOAD": str(shim), "UAM_NO_THREADS": str(limit)})
    try:
        deadline = time.monotonic() + 10
        while not listening(path):
            assert service.poll() is None and time.monotonic() < deadline, "Runner service did not start."
            time.sleep(0.01)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as bridge, bridge.makefile("rb") as replies:
            bridge.connect(path)

            def request(kind, session="limited", **fields):
                body = json.dumps({"id": kind, "type": kind, "sessionId": session, "controlToken": "token", **fields}).encode()
                bridge.sendall(struct.pack(">I", len(body)) + body)
                header = replies.read(4)
                assert len(header) == 4, f"The helper died on {kind} (exit {service.poll()})."
                return json.loads(replies.read(struct.unpack(">I", header)[0]))

            start = dict(cwd=str(directory), argv=["/bin/cat"])
            assert request("process.start", session="owner", cwd=str(directory), argv=["/bin/cat"])["ok"]
            limit.touch()
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as refused:
                refused.settimeout(10)
                refused.connect(path)
                assert refused.recv(1) == b"", "A bridge the helper could not serve was left open."
            assert request("process.start", **start)["error"]["code"] == "request_failed"
            limit.unlink()
            assert listening(path) and request("process.start", **start)["ok"], "A start that failed half-way kept its session."
            children = [entry for entry in pathlib.Path("/proc").iterdir() if entry.name.isdigit() and
                        (entry / "stat").exists() and (entry / "stat").read_text().rsplit(")", 1)[1].split()[1] == str(service.pid)]
            assert len(children) == 2, f"The program of the failed start still runs: {children}."
            for session in ("owner", "limited"):
                assert request("process.stop", session=session)["ok"] and request("process.remove", session=session)["ok"]
        assert subprocess.run([str(runner), "stop", "--socket", path], timeout=15).returncode == 0
        service.wait(timeout=15)
    finally:
        if service.poll() is None:
            service.kill()
            service.wait()


def check_output_survives_a_cleaned_temporary_folder(runner, directory):
    """The system cleans its temporary folder while a helper runs for weeks; saved output and later starts must not notice."""
    directory = directory / "own"  # Holds only this helper's output folder.
    temporary, path, log = directory / "tmp", str(directory / "o.sock"), directory / "output.log"
    temporary.mkdir(parents=True)
    with log.open("wb") as errors:
        service = subprocess.Popen([str(runner), "serve", "--socket", path], stdin=subprocess.DEVNULL, stderr=errors,
                                   env={**os.environ, "TMPDIR": str(temporary)})
    try:
        deadline = time.monotonic() + 10
        while not listening(path):
            assert service.poll() is None and time.monotonic() < deadline, "Runner service did not start."
            time.sleep(0.01)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as bridge, bridge.makefile("rb") as replies:
            bridge.connect(path)

            def request(kind, session, **fields):
                body = json.dumps({"id": kind, "type": kind, "sessionId": session, "controlToken": "token", **fields}).encode()
                bridge.sendall(struct.pack(">I", len(body)) + body)
                reply = json.loads(replies.read(struct.unpack(">I", replies.read(4))[0]))
                assert reply.get("ok"), f"{kind} failed: {reply}"
                return reply["result"]

            def output(session):
                data = b""
                while (poll := request("process.poll", session))["running"] or poll["stdoutBase64"]:
                    data += base64.b64decode(poll["stdoutBase64"])
                    assert time.monotonic() < deadline + 10, "The started process never finished."
                    time.sleep(0.02)
                return data

            request("process.start", "before", cwd=str(directory), argv=["/bin/sh", "-c", "printf early; read reply; printf late"])
            (spool,) = directory.glob("uam-runner-spool-*")
            assert spool.stat().st_mode & 0o777 == 0o700, "The saved output is not private."
            shutil.rmtree(temporary)
            request("process.write", "before", dataBase64="Cg==")
            assert output("before") == b"earlylate", "Output was lost with the temporary folder."
            shutil.rmtree(spool)
            request("process.start", "after", cwd=str(directory), argv=["/bin/sh", "-c", "printf again"])
            assert output("after") == b"again", "A removed output folder was not recreated."
            for session in ("before", "after"):
                request("process.remove", session)
        assert subprocess.run([str(runner), "stop", "--socket", path], timeout=15).returncode == 0
        service.wait(timeout=15)
        assert not list(directory.glob("uam-runner-spool-*")), "A stopped helper left its output folder."
    finally:
        if service.poll() is None:
            service.kill()
            service.wait()


def check_handle_shortage_keeps_sessions(runner, directory):
    """Out of file handles, new bridges wait; the helper and the processes it owns keep running."""
    path, log = str(directory / "h.sock"), directory / "handles.log"
    with log.open("wb") as errors:
        service = subprocess.Popen([str(runner), "serve", "--socket", path], stdin=subprocess.DEVNULL, stderr=errors)
    waiting = []
    try:
        deadline = time.monotonic() + 10
        while not listening(path):
            assert service.poll() is None and time.monotonic() < deadline, "Runner service did not start."
            time.sleep(0.01)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as bridge, bridge.makefile("rb") as replies:
            bridge.connect(path)

            def exchange(client, frames, kind, **fields):
                body = json.dumps({"id": kind, "type": kind, "sessionId": "owner", "controlToken": "token", **fields}).encode()
                client.sendall(struct.pack(">I", len(body)) + body)
                header = frames.read(4)
                assert len(header) == 4, f"The helper ended on {kind} (exit {service.poll()})."
                reply = json.loads(frames.read(struct.unpack(">I", header)[0]))
                assert reply.get("ok"), f"{kind} failed: {reply}"
                return reply["result"]

            exchange(bridge, replies, "process.start", cwd=str(directory), argv=["/bin/cat"])
            exchange(bridge, replies, "process.write", dataBase64=base64.b64encode(b"first ").decode())
            handles = [int(name) for name in os.listdir(f"/proc/{service.pid}/fd")]
            resource.prlimit(service.pid, resource.RLIMIT_NOFILE, (max(handles) + 1, resource.prlimit(service.pid, resource.RLIMIT_NOFILE)[1]))
            for _ in range(3):
                waiting.append(socket.socket(socket.AF_UNIX, socket.SOCK_STREAM))
                waiting[-1].connect(path)
            time.sleep(1)
            assert service.poll() is None, f"The helper ended for want of a handle (exit {service.returncode})."
            exchange(bridge, replies, "process.write", dataBase64=base64.b64encode(b"second").decode())  # The bridge that was served before still is.
            assert log.read_text().count("short of handles") == 1, "The shortage was not logged once."

            limit = resource.prlimit(service.pid, resource.RLIMIT_NOFILE)[1]
            resource.prlimit(service.pid, resource.RLIMIT_NOFILE, (limit, limit))
            waiting[-1].settimeout(10)
            with waiting[-1].makefile("rb") as frames:
                output = b""
                while output != b"first second":
                    output += base64.b64decode(exchange(waiting[-1], frames, "process.poll")["stdoutBase64"])
                    assert time.monotonic() < deadline + 10, f"A waiting bridge read {output} from the owned process afterwards."
                    time.sleep(0.02)
            exchange(bridge, replies, "process.stop")
            exchange(bridge, replies, "process.remove")
        assert subprocess.run([str(runner), "stop", "--socket", path], timeout=15).returncode == 0
        service.wait(timeout=15)
    finally:
        for client in waiting:
            client.close()
        if service.poll() is None:
            service.kill()
            service.wait()


def check_unserved_socket_cannot_hang(runner, directory):
    """A listener nobody accepts on, as a dead service leaves in a process it started, must not hold stop, bridge or start, and start replaces it."""
    path = str(directory / "u.sock")

    def run(command):
        return subprocess.run([str(runner), command, "--socket", path], stdin=subprocess.DEVNULL, timeout=40).returncode

    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
        listener.bind(path)
        listener.listen(4)
        assert run("stop") == 0, "Stop waited on a shutdown reply nobody will send."  # Connected, never answered, and no service lock.
        waiting = []
        try:
            while True:  # Fill the backlog: the next blocking connect would sleep until an accept.
                assert len(waiting) < 64, "The listen backlog never filled."
                waiting.append(socket.socket(socket.AF_UNIX, socket.SOCK_STREAM))
                waiting[-1].setblocking(False)
                try:
                    waiting[-1].connect(path)
                except BlockingIOError:
                    break
            assert run("bridge") == 2, "A bridge connected to a socket nobody serves."
            assert run("start") == 0, "Start did not replace a socket no service owns."  # The install would roll back otherwise.
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as probe:
                probe.connect(path)  # The replacement service answers where the old socket could not.
        finally:
            for client in waiting:
                client.close()
            assert run("stop") == 0, "The replacement service did not stop."  # Also on failure, so no detached service is left behind.


def verify(runner):
    runner = runner.resolve()
    body = json.dumps({"id": "closed-bridge", "type": "hello"}).encode()
    frames = (struct.pack(">I", len(body)) + body) * 64
    with tempfile.TemporaryDirectory(prefix="uam-closed-bridge-") as temporary:
        path = str(pathlib.Path(temporary).resolve() / "r.sock")
        # Popen restores SIGPIPE to its default, as a helper started over SSH has it.
        service = subprocess.Popen([str(runner), "serve", "--socket", path], stdin=subprocess.DEVNULL)
        try:
            deadline = time.monotonic() + 10
            while not listening(path):
                assert service.poll() is None and time.monotonic() < deadline, "Runner service did not start."
                time.sleep(0.01)
            for _ in range(20):
                while not listening(path):  # The listen backlog is small; a dead service fails below.
                    if service.poll() is not None or time.monotonic() > deadline + 20:
                        break
                    time.sleep(0.01)
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as bridge:
                    try:
                        bridge.connect(path)
                        bridge.sendall(frames)
                    except OSError:
                        break
            time.sleep(0.5)
            assert service.poll() is None, f"Runner service died after closed bridges (exit {service.returncode})."
            if sys.platform == "linux":  # The checks below read /proc and rely on Linux backlog behaviour.
                check_sockets_close_on_exec(service.pid)
                directory = pathlib.Path(temporary).resolve()
                check_started_processes_hold_only_standard_streams(service, runner, path, str(directory))
                check_bad_requests_keep_other_sessions(service, path, str(directory))
                check_unserved_socket_cannot_hang(runner, directory)
                check_children_reach_exec_safely(runner, directory)
                check_thread_limit_keeps_sessions(runner, directory)
                check_output_survives_a_cleaned_temporary_folder(runner, directory)
                check_handle_shortage_keeps_sessions(runner, directory)
            assert subprocess.run([str(runner), "stop", "--socket", path], timeout=15).returncode == 0
            service.wait(timeout=15)
        finally:
            if service.poll() is None:
                service.kill()
                service.wait()
    print("PASS: runner service survives closed bridges and bad requests, keeps its descriptors and does not hang on an unserved socket")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", required=True, type=pathlib.Path)
    verify(parser.parse_args().runner)
