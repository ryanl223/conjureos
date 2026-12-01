# A small HTTPS client: one request per connection, enough for JSON APIs.
#
#   import https
#   status, headers, body = https.request("GET", "api.github.com", "/zen",
#                                         {"User-Agent": "conjureos"})
#
# With secure=False it speaks plain HTTP, which is only for machines you
# trust, such as the host of a virtual machine.
import socket
import tls
import conjure

_context = None


def _tls_context():
    # Certificates are checked against the authorities in the bundle that the
    # build copies from the host onto the boot volume.
    global _context
    if _context is None:
        context = tls.SSLContext(tls.PROTOCOL_TLS_CLIENT)
        context.verify_mode = tls.CERT_REQUIRED
        context.load_verify_locations(conjure.read("ca-certificates.crt"))
        _context = context
    return _context


def request(method, host, path, headers=None, body=None, port=443, secure=True):
    """Returns (status, headers, body): an int, a dict with lower-case names, bytes."""
    sock = socket.socket()
    sock.connect(socket.getaddrinfo(host, port)[0][-1])
    stream = _tls_context().wrap_socket(sock, server_hostname=host) if secure else sock
    try:
        lines = ["%s %s HTTP/1.1" % (method, path), "Host: " + host, "Connection: close"]
        for name, value in (headers or {}).items():
            lines.append("%s: %s" % (name, value))
        if body is not None:
            lines.append("Content-Length: %d" % len(body))
        stream.write(("\r\n".join(lines) + "\r\n\r\n").encode())
        if body:
            stream.write(body)
        return _read_response(stream)
    finally:
        stream.close()


def _read_response(stream):
    status = int(stream.readline().split(None, 2)[1])
    headers = {}
    while True:
        line = stream.readline().strip()
        if not line:
            break
        name, _, value = line.decode().partition(":")
        headers[name.strip().lower()] = value.strip()

    if headers.get("transfer-encoding", "").lower() == "chunked":
        parts = []
        while True:
            size = int(stream.readline().split(b";")[0].strip() or b"0", 16)
            if size == 0:
                break
            parts.append(_read_exactly(stream, size))
            stream.readline()  # the line end after each chunk
        body = b"".join(parts)
    elif "content-length" in headers:
        body = _read_exactly(stream, int(headers["content-length"]))
    else:
        body = _read_to_end(stream)
    return status, headers, body


def _read_exactly(stream, count):
    parts = []
    while count > 0:
        data = stream.read(count)
        if not data:
            break
        parts.append(data)
        count -= len(data)
    return b"".join(parts)


def _read_to_end(stream):
    parts = []
    while True:
        data = stream.read(4096)
        if not data:
            return b"".join(parts)
        parts.append(data)
