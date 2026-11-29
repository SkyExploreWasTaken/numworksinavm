"""Fetch an official NumWorks .dfu firmware image for CI using env credentials.

Credentials are read strictly from NUMWORKS_EMAIL and NUMWORKS_PASSWORD (never
logged or written to disk). Intended for ephemeral CI runners so full firmware
tests can run without committing proprietary binaries.

  python fetch_firmware.py --out path/to/firmware.dfu
  python fetch_firmware.py --self-test
"""
import argparse
import html
import http.cookiejar
import http.server
import os
import re
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

DEFAULT_BASE_URL = "https://my.numworks.com"
USER_AGENT = "numworksinavm-ci/1.0"
MAX_RETRIES = 3
RETRY_BACKOFF_S = 2.0


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def _build_opener():
    jar = http.cookiejar.CookieJar()
    return urllib.request.build_opener(
        urllib.request.HTTPCookieProcessor(jar),
        _NoRedirect(),
    )


def _request(opener, method, url, *, accept="*/*", form=None, referer=None, origin=None, timeout=60):
    data = urllib.parse.urlencode(form).encode("utf-8") if form is not None else None
    headers = {"Accept": accept, "User-Agent": USER_AGENT}
    if data is not None:
        headers["Content-Type"] = "application/x-www-form-urlencoded"
        if origin:
            headers["Origin"] = origin
        if referer:
            headers["Referer"] = referer
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with opener.open(req, timeout=timeout) as resp:
            return resp.status, dict(resp.headers.items()), resp.read()
    except urllib.error.HTTPError as e:
        body = e.read() if e.fp is not None else b""
        return e.code, dict(e.headers.items()) if e.headers else {}, body


def _request_retried(opener, method, url, **kwargs):
    last_err = None
    for attempt in range(MAX_RETRIES):
        try:
            status, headers, body = _request(opener, method, url, **kwargs)
            if status >= 500 and attempt + 1 < MAX_RETRIES:
                time.sleep(RETRY_BACKOFF_S * (attempt + 1))
                continue
            return status, headers, body
        except (urllib.error.URLError, TimeoutError, OSError) as e:
            last_err = e
            if attempt + 1 < MAX_RETRIES:
                time.sleep(RETRY_BACKOFF_S * (attempt + 1))
                continue
            raise RuntimeError(f"Network error requesting {url}: {last_err}") from e
    raise RuntimeError(f"Request failed for {url}")


def _extract_csrf_token(html_text):
    patterns = (
        r'name=["\']authenticity_token["\'][^>]*value=["\']([^"\']+)["\']',
        r'value=["\']([^"\']+)["\'][^>]*name=["\']authenticity_token["\']',
        r'name=["\']csrf-token["\'][^>]*content=["\']([^"\']+)["\']',
        r'content=["\']([^"\']+)["\'][^>]*name=["\']csrf-token["\']',
    )
    for pat in patterns:
        m = re.search(pat, html_text, flags=re.IGNORECASE)
        if m:
            return html.unescape(m.group(1))
    return None


def _is_signin_redirect(status, headers):
    loc = headers.get("Location") or headers.get("location") or ""
    return 300 <= status < 400 and "/users/sign_in" in loc


def fetch_firmware(base_url, email, password, model, channel, out_path):
    base = base_url.rstrip("/")
    opener = _build_opener()

    signin_url = f"{base}/users/sign_in"
    status, _, body = _request_retried(opener, "GET", signin_url, accept="text/html")
    if status != 200:
        raise RuntimeError(f"Sign-in page returned HTTP {status}")
    token = _extract_csrf_token(body.decode("utf-8", errors="replace"))
    if not token:
        raise RuntimeError("Could not locate CSRF authenticity_token on sign-in page")

    status, headers, _ = _request_retried(
        opener,
        "POST",
        signin_url,
        accept="text/html",
        form={
            "authenticity_token": token,
            "user[email]": email,
            "user[password]": password,
        },
        origin=base,
        referer=signin_url,
    )
    if not (300 <= status < 400) or _is_signin_redirect(status, headers):
        raise RuntimeError(f"Authentication failed (HTTP {status})")

    fw_url = f"{base}/firmwares/{urllib.parse.quote(model)}/{urllib.parse.quote(channel)}.dfu"
    status, headers, dfu_bytes = _request_retried(
        opener, "GET", fw_url, accept="application/octet-stream"
    )
    if status != 200 or _is_signin_redirect(status, headers):
        raise RuntimeError(f"Firmware download failed for {model}/{channel}.dfu (HTTP {status})")
    if len(dfu_bytes) < 16 or dfu_bytes[:5] != b"DfuSe":
        raise RuntimeError("Downloaded payload is not a valid DfuSe .dfu image")

    out = Path(out_path)
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_suffix(out.suffix + ".tmp")
    tmp.write_bytes(dfu_bytes)
    tmp.replace(out)
    return len(dfu_bytes)


def _run_self_test():
    class MockHandler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            if self.path == "/users/sign_in":
                self.send_response(200)
                self.send_header("Content-Type", "text/html")
                self.send_header("Set-Cookie", "_nw_session=preauth; Path=/")
                self.end_headers()
                self.wfile.write(
                    b'<form><input type="hidden" name="authenticity_token" value="tok&#x2F;1&amp;2"></form>'
                )
                return
            if self.path == "/firmwares/N0120/stable.dfu":
                if "_nw_session=authed" not in (self.headers.get("Cookie") or ""):
                    self.send_response(302)
                    self.send_header("Location", "/users/sign_in")
                    self.end_headers()
                    return
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.end_headers()
                self.wfile.write(b"DfuSe\x01" + b"\x00" * 32)
                return
            if self.path == "/firmwares/N0120/bad.dfu":
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b"<html>not dfu</html>")
                return
            self.send_response(404)
            self.end_headers()

        def do_POST(self):
            if self.path != "/users/sign_in":
                self.send_response(404)
                self.end_headers()
                return
            length = int(self.headers.get("Content-Length") or "0")
            form = urllib.parse.parse_qs(self.rfile.read(length).decode("utf-8"))
            ok = (
                form.get("authenticity_token") == ["tok/1&2"]
                and form.get("user[email]") == ["ci@example.com"]
                and form.get("user[password]") == ["s3cret"]
            )
            if ok:
                self.send_response(302)
                self.send_header("Location", "/")
                self.send_header("Set-Cookie", "_nw_session=authed; Path=/")
                self.end_headers()
            else:
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b"Invalid email or password")

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), MockHandler)
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    try:
        base = f"http://127.0.0.1:{srv.server_address[1]}"
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "firmware.dfu"
            n = fetch_firmware(base, "ci@example.com", "s3cret", "N0120", "stable", out)
            assert n == 38 and out.read_bytes().startswith(b"DfuSe"), f"unexpected download: {n}"
            try:
                fetch_firmware(base, "ci@example.com", "wrong", "N0120", "stable", out)
                raise AssertionError("expected bad-password failure")
            except RuntimeError:
                pass
            try:
                fetch_firmware(base, "ci@example.com", "s3cret", "N0120", "bad", out)
                raise AssertionError("expected non-DfuSe rejection")
            except RuntimeError:
                pass
        print("fetch_firmware self-test PASSED")
    finally:
        srv.shutdown()
        srv.server_close()


def main():
    ap = argparse.ArgumentParser(description="Fetch NumWorks .dfu firmware using env credentials.")
    ap.add_argument("--out", help="Output .dfu path")
    ap.add_argument("--model", default="N0120")
    ap.add_argument("--channel", default="stable")
    ap.add_argument("--base-url", default=os.environ.get("NUMWORKS_URL", DEFAULT_BASE_URL))
    ap.add_argument("--self-test", action="store_true", help="Run loopback HTTP mock self-test")
    args = ap.parse_args()

    if args.self_test:
        _run_self_test()
        return 0

    if not args.out:
        ap.error("--out is required unless --self-test is set")

    email = os.environ.get("NUMWORKS_EMAIL", "").strip()
    password = os.environ.get("NUMWORKS_PASSWORD", "")
    if not email or not password:
        print("ERROR: NUMWORKS_EMAIL and NUMWORKS_PASSWORD environment variables are required.", file=sys.stderr)
        return 2

    size = fetch_firmware(args.base_url, email, password, args.model, args.channel, args.out)
    print(f"Downloaded {args.model}/{args.channel}.dfu ({size} bytes) -> {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
