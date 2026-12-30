"""Start a private service, preflight an entry, and check task isolation."""
from pathlib import Path
import subprocess
import tempfile
import time
from zygote_client import request

ROOT = Path(__file__).resolve().parents[1]


def run():
    with tempfile.TemporaryDirectory(prefix="sj-") as directory:
        path = Path(directory) / "agent.sock"
        service = subprocess.Popen(
            [ROOT / "sj", "--zygote", path, "examples/zygote_app.sj"], cwd=ROOT
        )
        try:
            deadline = time.monotonic() + 5
            while not path.is_socket():
                if service.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError("SuperJIT failed to start")
                time.sleep(0.01)

            def execute(**message):
                reply = request(path, message)
                if not reply.get("ok"):
                    raise RuntimeError(reply)
                return reply["result"]

            source = "return input.order.id"
            execute(op="check", source=source)
            print(execute(op="run", source=source, input={"order": {"id": 9007199254740993}}))
            for n in range(2):
                print(execute(op="call", id=f"invoice-{n}", function="add_task", args=[41]))
        finally:
            service.terminate()
            service.wait(timeout=10)


if __name__ == "__main__":
    run()
