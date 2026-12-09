"""Send commands to the probe DLL: python rb.py "cmd args" ["cmd2" ...]"""
import socket
import sys

s = socket.create_connection(('127.0.0.1', 47811), timeout=60)
f = s.makefile('rwb')
for cmd in sys.argv[1:]:
    f.write(cmd.encode() + b'\n'); f.flush()
    while (line := f.readline().decode('utf-8', 'replace')) not in ('.\n', ''):
        sys.stdout.write(line)
