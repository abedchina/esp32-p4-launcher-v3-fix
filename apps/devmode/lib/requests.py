# requests for Developer Mode: the launcher's HTTP(S) client (redirects, TLS, chunked)
#   import requests
#   r = requests.get("https://api.example.com/x", timeout=10)
#   print(r.status_code, r.text, r.json())
#   requests.post(url, json={"t": 25})   /  data=b"..." / headers={...}
import _net

try:
    import json as _json
except ImportError:
    _json = None


class Response:
    def __init__(self, status, ctype, body):
        self.status_code = status
        self.status = status
        self.reason = b"OK" if 200 <= status < 300 else b""
        self.content = body
        self.headers = {"Content-Type": ctype} if ctype else {}
        self.encoding = "utf-8"
        self.ok = 200 <= status < 400

    @property
    def text(self):
        return str(self.content, self.encoding)

    def json(self):
        return _json.loads(self.content)

    def close(self):
        pass

    def raise_for_status(self):
        if self.status_code >= 400:
            raise OSError("HTTP %d" % self.status_code)

    def __enter__(self):
        return self

    def __exit__(self, *a):
        pass


def request(method, url, data=None, json=None, headers=None, timeout=None, params=None, **kw):
    if params:
        q = "&".join("%s=%s" % (_quote(str(k)), _quote(str(v))) for k, v in params.items())
        url += ("&" if "?" in url else "?") + q
    h = dict(headers or {})
    if json is not None:
        data = _json.dumps(json)
        if not any(k.lower() == "content-type" for k in h):
            h["Content-Type"] = "application/json"
    if isinstance(data, dict):
        data = "&".join("%s=%s" % (_quote(str(k)), _quote(str(v))) for k, v in data.items())
        if not any(k.lower() == "content-type" for k in h):
            h["Content-Type"] = "application/x-www-form-urlencoded"
    if isinstance(data, str):
        data = data.encode()
    hs = "".join("%s: %s\r\n" % (k, v) for k, v in h.items()) or None
    ms = int((timeout if timeout is not None else 15) * 1000)
    st, ct, body = _net.http(method.upper(), url, hs, data, ms)
    return Response(st, ct, body)


def _quote(s):
    out = ""
    for ch in s:
        if ch.isalpha() or ch.isdigit() or ch in "-_.~":
            out += ch
        else:
            for b in ch.encode():
                out += "%%%02X" % b
    return out


def get(url, **kw):
    return request("GET", url, **kw)


def post(url, **kw):
    return request("POST", url, **kw)


def put(url, **kw):
    return request("PUT", url, **kw)


def patch(url, **kw):
    return request("PATCH", url, **kw)


def delete(url, **kw):
    return request("DELETE", url, **kw)


def head(url, **kw):
    return request("HEAD", url, **kw)
