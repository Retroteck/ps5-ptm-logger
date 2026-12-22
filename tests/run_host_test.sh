#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
LOGDIR="$(mktemp -d)"
trap 'if [[ -n "${PID:-}" ]]; then kill "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; fi; rm -rf "$LOGDIR"' EXIT
cc -std=gnu11 -O2 -Wall -Wextra -Werror -DPTM_HOST_TEST -DPTM_PORT=19090 \
  -DPTM_SAMPLE_INTERVAL=1 -DPTM_LOG_DIR='"'"$LOGDIR"'"' -Isrc \
  src/main.c tests/host_stubs.c -o tests/ptm-host-test
./tests/ptm-host-test >"$LOGDIR/server.log" 2>&1 & PID=$!
python3 - <<'PY'
import urllib.request,urllib.error,json,time,csv,io
base='http://127.0.0.1:19090'
def get(path):
    with urllib.request.urlopen(base+path,timeout=4) as x:return x.read()
def post(path,header=True):
    h={'X-PTM-Control':'1'} if header else {}
    req=urllib.request.Request(base+path,method='POST',headers=h,data=b'')
    return urllib.request.urlopen(req,timeout=4).read()
for _ in range(30):
    try:
        assert b'PS5 PTM Thermal' in get('/');break
    except Exception: time.sleep(.1)
else: raise AssertionError('Host test did not start')
try:post('/start',False)
except urllib.error.HTTPError as e:assert e.code==403
else:raise AssertionError('POST missing header was allowed')
assert json.loads(post('/start'))['logging']
time.sleep(2.2)
s=json.loads(get('/status'));assert s['samples']>=2,s
assert s['cpu_c'] is not None and s['soc_max_c'] is not None and s['fan_raw']
h=json.loads(get('/history'));assert len(h)>=2,h
try:get('/csv')
except urllib.error.HTTPError as e:assert e.code==409
else:raise AssertionError('CSV download interrupted running session')
first=json.loads(post('/stop'));assert not first['logging']
rows=list(csv.DictReader(io.StringIO(get('/csv').decode())))
assert len(rows)>=2 and rows[0]['cpu_c']
# Restart quickly: O_EXCL must prevent overwriting of the first file.
second=json.loads(post('/start'));assert second['logging'] and second['file']!=first['file']
assert not json.loads(post('/stop'))['logging']
assert b'Exiting' in post('/exit')
print('PASS: dashboard, POST control protection, telemetry, status, history, CSV, stop and exit')
PY
