#!/usr/bin/env python3
"""Heap budget of the linked firmware.

A failed allocation ends in a restart, so the heap must not run out in any
combination of things happening at once. Testing every combination is not
possible; adding up what each part can take at most is:

    heap the chip has left after the program's own data and code in RAM
  - what start-up takes for good (task stacks, WiFi, lwIP, drivers)
  - the most the network can hold at once (received data up to a full TCP
    window on every socket, WiFi frames being sent, a full TCP send buffer
    on every socket)
  = what is left for the firmware's own allocations

The build fails when that is less than the reserve in memory_budget.json.
TLS is not in the sum: the firmware starts a TLS connection only when enough
is free at that moment (kTlsMinFree in bd_diag.cpp) and tries again later
otherwise.

Calculated from the build: the heap size (linker symbols), the task stacks
(xTaskCreate calls) and the network buffers (sdkconfig). Measured on a
station and written into memory_budget.json: the rest of what start-up
takes ("startup_other_bytes"). A test build with CONFIG_HEAP_TASK_TRACKING
logs "heap after ..." for every start step; the last of these lines is
"free after start", see the note in the budget file.

  python scripts/check_memory.py build
"""
import argparse
import glob
import json
import os
import re
import subprocess
import sys

TASK_RE = re.compile(r'xTaskCreate(?:PinnedToCore)?\(\s*(\w+)\s*,\s*"(\w+)"\s*,\s*(\d+)')

# Where the heap regions end, per chip (soc memory layout of ESP-IDF 5.5).
LAYOUT = {
    'esp32s3': {
        'dram_end': 0x3FCE9710,       # the main region runs from _heap_start to here
        'extra_bytes': 0x5724,        # second DRAM region
        'rtc_end': 0x600FFFE8,        # RTC fast memory after _rtc_force_fast_end
    },
}


def read_sdkconfig(path):
    values = {}
    for line in open(path, encoding='utf-8', errors='replace'):
        m = re.match(r'^(CONFIG_\w+)=(.*)$', line.strip())
        if m:
            values[m.group(1)] = m.group(2).strip('"')
    return values


def symbols(build_dir):
    nm = project = None
    for line in open(os.path.join(build_dir, 'CMakeCache.txt'), encoding='utf-8', errors='replace'):
        if line.startswith('CMAKE_NM:'):
            nm = line.split('=', 1)[1].strip()
        elif line.startswith('CMAKE_PROJECT_NAME:'):
            project = line.split('=', 1)[1].strip()
    out = subprocess.run([nm, os.path.join(build_dir, project + '.elf')], capture_output=True, text=True).stdout
    found = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3:
            found[parts[2]] = int(parts[0], 16)
    return found


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('build_dir')
    ap.add_argument('--budget', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), 'memory_budget.json'))
    ap.add_argument('--sdkconfig', default=None)
    args = ap.parse_args()

    project = os.path.dirname(os.path.dirname(os.path.abspath(args.budget)))
    budget = json.load(open(args.budget, encoding='utf-8'))
    config = read_sdkconfig(args.sdkconfig or os.path.join(project, 'sdkconfig'))
    target = config.get('CONFIG_IDF_TARGET', '')
    if target not in LAYOUT or target not in budget['targets']:
        print('check_memory: no budget for target "%s", not checked' % target)
        return 0
    layout = LAYOUT[target]
    spec = budget['targets'][target]
    sym = symbols(args.build_dir)

    heap = (layout['dram_end'] - sym['_heap_start']) + layout['extra_bytes'] + \
           (layout['rtc_end'] - sym['_rtc_force_fast_end'])
    # What the data cache does not take of its 64 kB is heap (S3).
    if config.get('CONFIG_ESP32S3_DATA_CACHE_32KB') == 'y':
        heap += 0x8000

    stacks = {}
    for directory in budget.get('source_dirs', ['components', 'main']):
        for path in glob.glob(os.path.join(project, directory, '**', '*.c*'), recursive=True):
            for m in TASK_RE.finditer(open(path, encoding='utf-8', errors='replace').read()):
                stacks[m.group(2)] = int(m.group(3))
    for name, source in budget.get('other_stacks', {}).items():
        rel, pattern = source.split(':', 1)
        m = re.search(pattern, open(os.path.join(project, rel), encoding='utf-8', errors='replace').read())
        if not m:
            print('check_memory: stack size of "%s" not found in %s' % (name, rel))
            return 1
        stacks[name] = int(m.group(1))

    def cfg(name):
        return int(config.get(name, 0))

    frame = budget['wifi_frame_bytes']
    static_rx = cfg('CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM') * frame
    startup = sum(stacks.values()) + static_rx + spec['startup_other_bytes']
    after_start = heap - startup

    wifi_tx = cfg('CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM') * frame
    rel, pattern = budget['server_sockets'].split(':', 1)
    m = re.search(pattern, open(os.path.join(project, rel), encoding='utf-8', errors='replace').read())
    sockets = (int(m.group(1)) if m else 0) + budget['client_sockets']
    tcp = sockets * cfg('CONFIG_LWIP_TCP_SND_BUF_DEFAULT')
    # A receive buffer is as large as its frame and is held until the socket's
    # owner reads it. So received data is bounded twice: by the number of
    # buffers, and by what the sockets accept - a full TCP window each, plus
    # the bookkeeping of the frames queued on it.
    by_count = cfg('CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM') * frame
    by_window = sockets * (cfg('CONFIG_LWIP_TCP_WND_DEFAULT') +
                           cfg('CONFIG_LWIP_TCP_RECVMBOX_SIZE') * budget['rx_frame_overhead_bytes'])
    wifi_rx = min(by_count, by_window)
    left = after_start - wifi_rx - wifi_tx - tcp
    reserve = budget['reserve_bytes']

    def row(text, value, sign=' '):
        print('  %s %-58s %8d' % (sign, text, value))

    print('check_memory: heap budget (%s), bytes' % target)
    row('heap after the program\'s data and code in RAM', heap)
    row('task stacks: ' + ', '.join('%s %d' % kv for kv in sorted(stacks.items())), sum(stacks.values()), '-')
    row('WiFi static receive buffers', static_rx, '-')
    row('rest of start-up (measured, see the budget file)', spec['startup_other_bytes'], '-')
    row('free after start', after_start, '=')
    row('received data waiting in %d sockets, at most' % sockets, wifi_rx, '-')
    row('WiFi frames being sent, at most', wifi_tx, '-')
    row('TCP send buffers, %d sockets' % sockets, tcp, '-')
    row('left with the network at its limit', left, '=')
    row('required', reserve)
    if left < reserve:
        print('check_memory: FAILED - %d bytes short. Less data or code in RAM, smaller stacks or fewer '
              'network buffers.' % (reserve - left))
        return 1
    print('check_memory: ok, %d bytes above the reserve' % (left - reserve))
    return 0


if __name__ == '__main__':
    sys.exit(main())
