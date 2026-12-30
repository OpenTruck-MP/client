#!/usr/bin/env python3
"""Offline test of the player count and job reports (net/stats.h). Stdlib only, about 15 s. Plays the site for stats_selftest.exe,
which refuses one report on purpose, and checks what arrived.

  python -I test/stats_test.py [stats_selftest.exe]

Prints PASS/FAIL per check; exit code = failures.
"""
import http.server
import json
import os
import re
import subprocess
import sys
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.join(HERE, '..', 'build', 'client', 'Release', 'stats_selftest.exe')
fails, got, step, refused = 0, [], ['start'], []


def check(ok, what):
    global fails
    print('PASS' if ok else 'FAIL', what, flush=True)
    fails += not ok


class Site(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        no = bool(body.get('jobs')) and not refused  # the first job report: it has to come again
        if no:
            refused.append(body)
        got.append((step[0], body, dict(self.headers)))
        self.send_response(503 if no else 200)
        page = b'x' * 3000 if no else b''  # an error page bigger than the client reads
        self.send_header('Content-Length', str(len(page)))
        self.end_headers()
        self.wfile.write(page)

    def log_message(self, *args):
        pass


site = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Site)
threading.Thread(target=site.serve_forever, daemon=True).start()
run = subprocess.Popen([EXE, f'http://127.0.0.1:{site.server_port}/api/stats'], stdout=subprocess.PIPE, text=True)
lines = []
for line in run.stdout:
    lines.append(line.strip())
    if line.startswith('step '):
        step[0] = line.split()[1]
check(run.wait(10) == 0, 'the test program finished')


def at(*names):
    return [b for s, b, _ in got if s in names]


check(not at('start', 'alone', 'alone2'), 'nothing is sent without a server')
check(len(at('joined')) >= 2 and all(set(b) == {'id', 'game'} for b in at('joined')), f"a ping right away and again: {len(at('joined'))}")
check(all(re.fullmatch('[0-9a-f]{32}', b['id']) and b['game'] == 'ats' for _, b, _ in got), 'a random number and the game')
check(any("didn't take it: HTTP 503" in line for line in lines), 'the log says which error the site gave')
jobs = [j for b in at('job') for j in b.get('jobs', [])]
check(len(jobs) == 2 and jobs[0] == jobs[1] and jobs[0]['km'] == 322, f'a refused job comes again with the same number, then never more: {jobs}')
check(at('off')[-1:] == [{**at('joined')[0], 'stop': True}] and not at('off2'), 'off: out of the count at once, then silence')
check(at('on') and not any('jobs' in b for b in at('on')), 'the job from while it was off is never sent')
check(len({b['id'] for _, b, _ in got}) == 1, 'a core reload is still the same player')
check(at('left')[-1:] and at('left')[-1].get('stop') is True, 'leaving the server takes you out of the count')
check(set().union(*(set(b) for _, b, _ in got)) <= {'id', 'game', 'jobs', 'stop'}, 'nothing else is ever in it')
headers = {k.lower() for _, _, h in got for k in h}
check(headers <= {'host', 'user-agent', 'content-type', 'content-length', 'connection', 'cache-control', 'pragma', 'accept'}, f'no extra headers: {sorted(headers)}')
check(int(lines[-1].split()[-1]) < 1000, 'the thread stops quickly')
if fails:
    print('\n'.join(lines))
    for item in got:
        print(item[0], item[1])
print('all passed' if not fails else f'{fails} failed')
sys.exit(fails)
