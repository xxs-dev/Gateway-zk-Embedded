"""Raw HTTP over loopback TLS. No URL library may normalize the request target."""

import socket
import ssl
import sys
import time
from pathlib import Path

if sys.argv[1] == "port":
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        print(sock.getsockname()[1])
    sys.exit(0)

port = int(sys.argv[1])
headers = Path(sys.argv[2]).read_bytes()
cert = Path(sys.argv[3]) / "server.crt"
tls = ssl.create_default_context(cafile=str(cert))
tls.check_hostname = False  # Private CA pin above; test cert identifies the fixture, not an IP.
paths = (
    "/api/v2/control/batch",
    "//api/v2/control/batch",
    "/api/v2/control/../control/batch",
    "/api/v2/control/batch/",
    "/API/V2/CONTROL/BATCH",
    "/api/v2/control%2fbatch",
    "/api/v2/control/%2e%2e/control/batch",
    "/api/v2/control/batch?dryRun=false",
    "/api/v2/diag/execute",
    "/api/v2/debug-mode",
    "/api/v2/ota/jobs",
    "/api/v2/config/delete",
)
for path in paths:
    for attempt in range(50):
        try:
            plain = socket.create_connection(("127.0.0.1", port), timeout=2)
            break
        except ConnectionRefusedError:
            if attempt == 49:
                raise
            time.sleep(0.05)
    with tls.wrap_socket(plain, server_hostname="localhost") as client:
        # An intentionally outstanding body proves the decision happened at header dispatch.
        client.sendall(
            b"POST "
            + path.encode()
            + b" HTTP/1.1\r\nHost: localhost\r\n"
            + headers
            + b"Content-Length: 128\r\nConnection: close\r\n\r\n"
        )
        with client.makefile("rb") as response:
            status = response.readline().split()
            assert status[1] == b"403", (path, status)
            assert b"station_route_denied" in response.read(), path
