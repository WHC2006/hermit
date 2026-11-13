#!/usr/bin/env python3
"""Minimal Tencent Cloud API client (TC3-HMAC-SHA256), stdlib only.

Tencent Cloud Automation Assistant (TAT) lets us run a command on a
Lighthouse instance without SSH. Credentials are read from a CSV exported by
the console ("SecretId,SecretKey") or from the environment, and are never
printed.

    scripts/tencent_tat.py whoami
    scripts/tencent_tat.py instances
    scripts/tencent_tat.py run <instance-id> -- <command...>

Credentials come from TENCENT_SECRET_ID/TENCENT_SECRET_KEY, or from a
console-exported CSV passed with --cred. No path is baked in: a default that
points at one developer's home directory is a way to read a secret file by
accident.

Only python3's stdlib is used: the target machines and the CI images for this
repo cannot be assumed to have the vendor SDK installed. The official CLI
(`pip install tccli`, then `tccli tat RunCommand ...`) is the fuller tool and
is preferred where pip exists; this script exists for the case where it does
not, and for keeping the signing path readable in-tree.
"""

import argparse
import base64
import hashlib
import hmac
import json
import os
import sys
import time
import urllib.error
import urllib.request

# Lighthouse (lightweight application server) and TAT live on separate
# endpoints; a key that works for one does not imply the other.
EP_LIGHTHOUSE = "lighthouse.tencentcloudapi.com"
EP_TAT = "tat.tencentcloudapi.com"
EP_CVM = "cvm.tencentcloudapi.com"

# The service name is part of the signature scope, so each endpoint signs with
# its own. Using one for the other yields AuthFailure.SignatureFailure, not a
# useful error about the wrong service.
SERVICE_OF = {
    EP_LIGHTHOUSE: "lighthouse",
    EP_TAT: "tat",
    EP_CVM: "cvm",
}


def read_credentials(path):
    """Return (secret_id, secret_key). Values are stripped, never logged."""
    sid = os.environ.get("TENCENT_SECRET_ID", "").strip()
    skey = os.environ.get("TENCENT_SECRET_KEY", "").strip()
    if sid and skey:
        return sid, skey
    if not path or not os.path.exists(path):
        return "", ""
    with open(path, "r", encoding="utf-8-sig") as f:
        lines = [l.rstrip("\r\n") for l in f if l.strip()]
    if len(lines) < 2:
        return "", ""
    cols = lines[1].split(",")
    if len(cols) < 2:
        return "", ""
    return cols[0].strip(), cols[1].strip()


def _hmac(key, msg):
    return hmac.new(key, msg.encode("utf-8"), hashlib.sha256).digest()


def call(secret_id, secret_key, endpoint, action, version, payload,
         region=""):
    """Signed POST. Returns (http_status, parsed_json_or_raw_text)."""
    body = json.dumps(payload, separators=(",", ":"), ensure_ascii=False)
    ts = int(time.time())
    date = time.strftime("%Y-%m-%d", time.gmtime(ts))
    service = SERVICE_OF.get(endpoint, endpoint.split(".")[0])

    # Step 1: canonical request. Only the headers we actually send are
    # signed: content-type, host, and the action's own x-tc-* headers.
    signed = {"content-type": "application/json", "host": endpoint}
    headers = {
        "Content-Type": "application/json",
        "Host": endpoint,
        "X-TC-Action": action,
        "X-TC-Version": version,
        "X-TC-Timestamp": str(ts),
    }
    if region:
        headers["X-TC-Region"] = region
        signed["x-tc-region"] = region
    signed_headers = ";".join(sorted(signed))
    canonical_headers = "".join("%s:%s\n" % (k, signed[k])
                                for k in sorted(signed))
    hashed_payload = hashlib.sha256(body.encode("utf-8")).hexdigest()
    canonical_request = "\n".join([
        "POST", "/", "", canonical_headers, signed_headers, hashed_payload,
    ])

    # Step 2: string to sign.
    credential_scope = "%s/%s/tc3_request" % (date, service)
    sts = "\n".join([
        "TC3-HMAC-SHA256", str(ts), credential_scope,
        hashlib.sha256(canonical_request.encode("utf-8")).hexdigest(),
    ])

    # Step 3: signature.
    k_date = _hmac(("TC3" + secret_key).encode("utf-8"), date)
    k_svc = _hmac(k_date, service)
    k_signing = _hmac(k_svc, "tc3_request")
    signature = hmac.new(k_signing, sts.encode("utf-8"),
                         hashlib.sha256).hexdigest()

    auth = ("TC3-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, "
            "Signature=%s" % (secret_id, credential_scope, signed_headers,
                              signature))
    headers["Authorization"] = auth

    req = urllib.request.Request(
        "https://" + endpoint + "/", data=body.encode("utf-8"),
        headers=headers, method="POST")
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, json.loads(r.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        raw = e.read().decode("utf-8", "replace")
        try:
            return e.code, json.loads(raw)
        except ValueError:
            return e.code, raw


def err_of(resp):
    """Return the API error string, or '' when the call succeeded."""
    if not isinstance(resp, dict):
        return "non-json response"
    r = resp.get("Response", {})
    if "Error" in r:
        e = r["Error"]
        return "%s: %s" % (e.get("Code", "?"), e.get("Message", "?"))
    return ""


def cmd_whoami(args, sid, skey):
    """No single identity endpoint exists on these products, so probe the
    cheapest read-only call on each endpoint we care about and report which
    ones the key can reach."""
    probes = [
        ("lighthouse", EP_LIGHTHOUSE, "DescribeRegions", "2020-03-24", {}),
        ("tat", EP_TAT, "DescribeCommands", "2020-10-28", {"Limit": 1}),
        ("cvm", EP_CVM, "DescribeRegions", "2017-03-12", {}),
    ]
    for name, ep, action, ver, payload in probes:
        status, resp = call(sid, skey, ep, action, ver, payload,
                            region=args.region)
        e = err_of(resp)
        if e:
            print("%-11s %s  %s" % (name, status, e))
        else:
            rid = resp.get("Response", {}).get("RequestId", "")
            print("%-11s %s  ok  RequestId=%s" % (name, status, rid))


def cmd_instances(args, sid, skey):
    status, resp = call(sid, skey, EP_LIGHTHOUSE, "DescribeInstances",
                        "2020-03-24", {"Limit": 100}, region=args.region)
    e = err_of(resp)
    if e:
        print("error: %s (http %s)" % (e, status), file=sys.stderr)
        return 1
    lst = resp.get("Response", {}).get("InstanceSet") or []
    if not lst:
        print("no Lighthouse instances in %s" % args.region)
        return 0
    print("%-22s %-18s %-15s %-10s %s" %
          ("InstanceId", "Name", "PublicIp", "State", "Region"))
    for i in lst:
        print("%-22s %-18s %-15s %-10s %s" % (
            i.get("InstanceId", ""),
            (i.get("InstanceName") or "")[:18],
            i.get("PublicAddresses", [""])[0]
            if i.get("PublicAddresses") else "",
            i.get("InstanceState", ""),
            i.get("Region") or args.region,
        ))
    return 0


def cmd_run(args, sid, skey):
    if not args.command:
        print("error: no command given (use: run <id> -- <cmd...>)",
              file=sys.stderr)
        return 2
    command = " ".join(args.command)
    # A TAT command is base64-encoded; the invocation names it by id, so the
    # payload is never on a shell command line of the remote host.
    # RunCommand takes these fields flat (a nested "Command" object is
    # rejected with MissingParameter: Content), unlike CreateCommand.
    payload = {
        "InstanceIds": [args.instance],
        "Content": base64.b64encode(command.encode("utf-8")).decode(),
        "CommandType": "SHELL",
        "Timeout": args.timeout,
    }
    if args.workdir:
        payload["WorkingDirectory"] = args.workdir
    status, resp = call(sid, skey, EP_TAT, "RunCommand", "2020-10-28",
                        payload, region=args.region)
    e = err_of(resp)
    if e:
        print("error: %s (http %s)" % (e, status), file=sys.stderr)
        return 1
    inv = resp.get("Response", {}).get("InvocationId", "")
    print("InvocationId=%s" % inv)
    if not args.wait:
        return 0

    # Poll the invocation until it leaves a running state.
    deadline = time.time() + args.wait
    seen = ""
    while time.time() < deadline:
        time.sleep(2)
        st, r = call(sid, skey, EP_TAT, "DescribeInvocationTasks",
                     "2020-10-28",
                     {"Filters": [{"Name": "invocation-id", "Values": [inv]}],
                      "HideOutput": False}, region=args.region)
        if err_of(r):
            continue
        tasks = (r.get("Response", {}).get("InvocationTaskSet") or [])
        if not tasks:
            continue
        t = tasks[0]
        seen = t.get("TaskStatus", "")
        if seen not in ("PENDING", "DELIVERING", "RUNNING"):
            out = t.get("TaskResult", {}) or {}
            # Output is base64 on the wire; a raw write would print the
            # encoded form, which looks like garbage rather than an error.
            raw = out.get("Output", "") or ""
            try:
                sys.stdout.write(base64.b64decode(raw).decode("utf-8",
                                                              "replace"))
            except Exception:
                sys.stdout.write(raw)
            if out.get("ExitCode") is not None:
                print("\n[exit %s, status %s]" % (out.get("ExitCode"), seen))
            else:
                print("\n[status %s]" % seen)
            return 0 if out.get("ExitCode") in (0, None) else 1
    print("[timeout waiting for %s; last status %s]" % (inv, seen or "?"),
          file=sys.stderr)
    return 1


def main(argv):
    # Everything after a bare "--" is the remote command, verbatim. Split it
    # off before argparse sees it: REMAINDER would also swallow flags that
    # belong to this tool ("--wait" ended up running on the remote host as a
    # command named --wait, exit 127).
    remote = []
    if "--" in argv:
        i = argv.index("--")
        remote = argv[i + 1:]
        argv = argv[:i]

    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cred", default=os.environ.get("TENCENT_CRED",
                                                     ""))
    ap.add_argument("--region", default=os.environ.get("TENCENT_REGION",
                                                       "ap-guangzhou"))
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("whoami")
    sub.add_parser("instances")
    r = sub.add_parser("run")
    r.add_argument("instance")
    r.add_argument("--timeout", type=int, default=60)
    r.add_argument("--workdir", default="")
    r.add_argument("--wait", type=int, default=90,
                   help="seconds to poll for the result; 0 = do not wait")
    r.add_argument("command", nargs="*")
    args = ap.parse_args(argv)
    if remote:
        args.command = remote

    sid, skey = read_credentials(args.cred)
    if not sid or not skey:
        print("no credentials: set TENCENT_SECRET_ID/TENCENT_SECRET_KEY "
              "or pass --cred <csv>", file=sys.stderr)
        return 2
    if getattr(args, "command", None) and args.command[0] == "--":
        args.command = args.command[1:]

    if args.cmd == "whoami":
        return cmd_whoami(args, sid, skey)
    if args.cmd == "instances":
        return cmd_instances(args, sid, skey)
    if args.cmd == "run":
        return cmd_run(args, sid, skey)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
