#!/usr/bin/env python3
import asyncio
import subprocess
import sys
import os

PORT = 5556

async def read_stream_until(name, stream, prompts, on_match):
    buffer = ""
    try:
        while True:
            char = await stream.read(1)
            if not char:
                break
            text = char.decode('utf-8', errors='ignore')
            # Print to stdout so the user/runner can see progress
            sys.stdout.write(text)
            sys.stdout.flush()
            buffer += text
            for prompt in prompts:
                if buffer.endswith(prompt):
                    await on_match(name, prompt)
                    buffer = ""
                    break
    except asyncio.CancelledError:
        pass
    except Exception as e:
        print(f"\n[{name}] Reader error: {e}")

async def run_test():
    # 1. Compile server.c and client.c
    print("Compiling server.c and client.c...")
    server_compile = subprocess.run(
        ["gcc", "-Wall", "-Wextra", "-o", "server_test", "server.c", "-lpthread"],
        capture_output=True, text=True
    )
    if server_compile.returncode != 0:
        print("Server compilation failed!")
        print(server_compile.stderr)
        return False

    client_compile = subprocess.run(
        ["gcc", "-Wall", "-Wextra", "-o", "client_test", "client.c", "-lpthread"],
        capture_output=True, text=True
    )
    if client_compile.returncode != 0:
        print("Client compilation failed!")
        print(client_compile.stderr)
        return False

    print("Compilation successful.")

    # 2. Start server
    server_proc = await asyncio.create_subprocess_exec(
        "./server_test", str(PORT),
        stdin=asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.STDOUT
    )
    print(f"Server started on port {PORT} (pid={server_proc.pid})")

    # Give the server a small moment to bind
    await asyncio.sleep(0.5)

    clients = []
    client_tasks = []

    # Helper to start a client
    async def start_client(name):
        proc = await asyncio.create_subprocess_exec(
            "./client_test", "127.0.0.1", str(PORT),
            stdin=asyncio.subprocess.PIPE,
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.STDOUT
        )
        clients.append((name, proc))
        print(f"Client {name} started (pid={proc.pid})")
        return proc

    # Callback when a client receives a prompt
    ans_counts = {"Alice": 1, "Bob": 1, "Charlie": 1}
    async def client_match(name, prompt):
        # Find proc
        proc = next(p for n, p in clients if n == name)
        if prompt == "Enter your name> ":
            print(f"\n[TEST] Sending name '{name}' to client...")
            proc.stdin.write(f"{name}\n".encode())
            await proc.stdin.drain()
        elif prompt == "Your answer> ":
            ans_num = ans_counts[name]
            ans_text = f"Funny Answer {ans_num} from {name}"
            print(f"\n[TEST] Sending answer '{ans_text}' to client {name}...")
            proc.stdin.write(f"{ans_text}\n".encode())
            await proc.stdin.drain()
            ans_counts[name] += 1
        elif prompt == "Vote (A or B)> ":
            print(f"\n[TEST] Sending vote 'A' to client {name}...")
            proc.stdin.write("A\n".encode())
            await proc.stdin.drain()

    # We will start 3 clients sequentially to make the join sequence predictable
    proc_alice = await start_client("Alice")
    task_alice = asyncio.create_task(
        read_stream_until(
            "Alice", proc_alice.stdout,
            ["Enter your name> ", "Your answer> ", "Vote (A or B)> "],
            client_match
        )
    )
    client_tasks.append(task_alice)
    await asyncio.sleep(0.2)

    proc_bob = await start_client("Bob")
    task_bob = asyncio.create_task(
        read_stream_until(
            "Bob", proc_bob.stdout,
            ["Enter your name> ", "Your answer> ", "Vote (A or B)> "],
            client_match
        )
    )
    client_tasks.append(task_bob)
    await asyncio.sleep(0.2)

    proc_charlie = await start_client("Charlie")
    task_charlie = asyncio.create_task(
        read_stream_until(
            "Charlie", proc_charlie.stdout,
            ["Enter your name> ", "Your answer> ", "Vote (A or B)> "],
            client_match
        )
    )
    client_tasks.append(task_charlie)

    # Server reader/controller
    async def server_match(name, prompt):
        if prompt == "joined (3/8)":
            print("\n[TEST] 3 players registered. Sending ENTER to server to start game...")
            server_proc.stdin.write(b"\n")
            await server_proc.stdin.drain()

    task_server = asyncio.create_task(
        read_stream_until(
            "Server", server_proc.stdout,
            ["joined (3/8)"],
            server_match
        )
    )

    # Wait for the server to finish or timeout
    try:
        # 45 seconds timeout for 3 rounds of Quiplash (scoring takes 6s * 3 = 18s)
        await asyncio.wait_for(server_proc.wait(), timeout=45.0)
        print("\nServer terminated successfully.")
        success = True
    except asyncio.TimeoutError:
        print("\nTest timed out!")
        success = False
    finally:
        # Cleanup
        print("Cleaning up processes...")
        task_server.cancel()
        for task in client_tasks:
            task.cancel()
        
        # Kill server
        if server_proc.returncode is None:
            try:
                server_proc.terminate()
                await server_proc.wait()
            except Exception:
                pass
        
        # Kill clients
        for name, proc in clients:
            if proc.returncode is None:
                try:
                    proc.terminate()
                    await proc.wait()
                except Exception:
                    pass

        # Remove test executables
        for executable in ["server_test", "client_test"]:
            if os.path.exists(executable):
                try:
                    os.remove(executable)
                except Exception:
                    pass

    return success

if __name__ == "__main__":
    if sys.platform == 'win32':
        asyncio.set_event_loop_policy(asyncio.WindowsSelectorEventLoopPolicy())
    
    success = asyncio.run(run_test())
    if success:
        print("\n=== INTEGRATION TEST PASSED ===")
        sys.exit(0)
    else:
        print("\n=== INTEGRATION TEST FAILED ===")
        sys.exit(1)
