#!/usr/bin/env python3
"""Worst-case stack use per task, from the compiler's call graph.

Every object is compiled with -fcallgraph-info=su, which leaves a .ci file
next to it: the functions it defines with their stack frame size, and whom
they call. This script joins them, walks the graph from each task's entry
function and compares the deepest path with the stack the task is created
with. The build fails when a task has less than the required reserve.

What the compiler cannot see is described in stack_budget.json:

  * calls through pointers and virtual calls ("indirect"): which functions a
    calling function can reach that way. Both sides are patterns, matched
    against a function's symbol name, its readable name and the source file
    it is defined in (each at the start of a line for ^). Such a call is taken to reach the
    deepest of them, nested up to "indirect_levels" deep. A function whose
    indirect calls are not described counts nothing for them; the table says
    how many of those a task can reach and --unresolved lists them.
  * functions without a .ci file (libc, ROM, the WiFi libraries): a table of
    assumed frame sizes ("external_frames").
  * functions that are linked but never called with this configuration
    ("not_reached"), each with its reason.

So the result is an estimate that errs on the high side where the lists are
complete. The station logs the real high-water marks ("stack headroom" in the
log, two minutes after start and then hourly); compare them after changing
the lists.

  python scripts/check_stack.py build            table, exit 1 on a failure
  python scripts/check_stack.py build -v         with the deepest path per task
  python scripts/check_stack.py build --task net -v
"""
import argparse
import glob
import json
import os
import re
import subprocess
import sys

NODE_RE = re.compile(r'^node: \{ title: "(.*?)" label: "(.*)"( shape : ellipse)? \}$')
EDGE_RE = re.compile(r'^edge: \{ sourcename: "(.*?)" targetname: "(.*?)"')
SIZE_RE = re.compile(r'(\d+) bytes \(([a-z,]+)\)')
TASK_RE = re.compile(r'xTaskCreate(?:PinnedToCore)?\(\s*(\w+)\s*,\s*"(\w+)"\s*,\s*(\d+)')
INDIRECT = '__indirect_call'


class Graph:
    def __init__(self):
        self.size = {}      # title -> frame bytes, defined functions only
        self.dynamic = set()  # frames the compiler could not bound (alloca, VLA)
        self.name = {}      # title -> readable name
        self.where = {}     # title -> source file and line of the definition or declaration
        self.calls = {}     # title -> set of callee titles
        self.skipped = set()  # "not_reached" in the budget

    def load(self, path):
        with open(path, encoding='utf-8', errors='replace') as f:
            for line in f:
                line = line.rstrip('\n')
                m = NODE_RE.match(line)
                if m:
                    title, label, external = m.group(1), m.group(2), m.group(3)
                    parts = label.split('\\n')
                    self.name.setdefault(title, parts[0])
                    if len(parts) > 1 and (not external or title not in self.where):
                        self.where[title] = parts[1].replace('\\\\', '/')
                    if not external:
                        s = SIZE_RE.search(label)
                        if s:
                            # An inline function compiled into several objects: the largest.
                            self.size[title] = max(self.size.get(title, 0), int(s.group(1)))
                            if s.group(2) == 'dynamic':
                                self.dynamic.add(title)
                    continue
                m = EDGE_RE.match(line)
                if m:
                    self.calls.setdefault(m.group(1), set()).add(m.group(2))

    def text(self, title):
        """What the patterns of the budget are matched against, one item per line:
        symbol name, readable name, source file."""
        return '\n'.join((title.rsplit(':', 1)[-1], self.name.get(title, ''), self.where.get(title, '')))

    def find(self, function):
        """Title of a function given by its plain name (static or global)."""
        hits = [t for t in self.size if t == function or t.endswith(':' + function)]
        if not hits:
            pattern = re.compile(r'(^|[ :*&])' + re.escape(function) + r'\(')
            hits = [t for t in self.size if pattern.search(self.name.get(t, ''))]
        return hits[0] if len(hits) == 1 else None


def deepest(graph, entry, external_sizes, external_default, stop_at, indirect, levels):
    """Deepest path from entry: (bytes, path, notes, frame function).

    A call through a pointer costs the deepest of the functions it can reach,
    and those may call through pointers again. Followed without limit that
    strings unrelated functions into one path, so the nesting is bounded:
    at level 0 an indirect call costs nothing, at level n it reaches its
    targets at level n-1. A target in the caller's own group (the same entry
    of "indirect") is followed without its indirect calls, unless the entry
    says "nested": otherwise a group that can reach itself, like a library
    with tables of its own functions, is counted once per level.
    """
    recursion = set()
    unknown = {}
    unresolved = set()

    def frame(title):
        if title in graph.size:
            return graph.size[title]
        if title == INDIRECT or title in graph.skipped:
            return 0
        for pattern, size in external_sizes:
            if pattern.search(title):
                return size
        unknown[title] = external_default
        return external_default

    resolved = {}
    groups = {}

    def group(title):
        """Index of the first entry of "indirect" the function belongs to."""
        if title not in groups:
            text = graph.text(title)
            groups[title] = next((i for i, entry in enumerate(indirect) if entry[0].search(text)), None)
        return groups[title]

    def callees(title):
        """(direct callees, indirect targets or None)"""
        if title in resolved:
            return resolved[title]
        out = graph.calls.get(title, ())
        targets = None
        if any(p.search(graph.text(title)) for p in stop_at):
            out = ()
        elif INDIRECT in out:
            out = set(out) - {INDIRECT}
            if group(title) is None:
                unresolved.add(title)
            else:
                targets = indirect[group(title)][1]
        resolved[title] = (out, targets)
        return resolved[title]

    depth = [dict() for _ in range(levels + 1)]
    best = [dict() for _ in range(levels + 1)]

    def indirect_cost(caller, targets, level):
        """(bytes, target, level of the target) of an indirect call made at `level`."""
        if level == 0 or not targets:
            return 0, None, None
        target, cost, at = None, 0, None
        own = group(caller)
        for t in targets:
            target_level = 0 if group(t) == own and not indirect[own][2] else level - 1
            d = walk(t, target_level)
            if d > cost:
                target, cost, at = t, d, target_level
        return cost, target, at

    def walk(start, level):
        memo = depth[level]
        if start in memo:
            return memo[start]
        # Iterative depth-first walk over direct calls; an edge back into the
        # current path is recursion and counted once.
        on_path = {start}
        stack = [(start, iter(callees(start)[0]))]
        while stack:
            title, it = stack[-1]
            advanced = False
            for callee in it:
                if callee in memo:
                    continue
                if callee in on_path:
                    recursion.add(callee)
                    continue
                on_path.add(callee)
                stack.append((callee, iter(callees(callee)[0])))
                advanced = True
                break
            if advanced:
                continue
            stack.pop()
            on_path.discard(title)
            direct, targets = callees(title)
            child, child_depth, via = None, 0, None
            for callee in direct:
                d = memo.get(callee)
                if d is not None and d > child_depth:
                    child, child_depth = callee, d
            if targets is not None:
                cost, target, at = indirect_cost(title, targets, level)
                if cost > child_depth:
                    child, child_depth, via = target, cost, at
            memo[title] = frame(title) + child_depth
            best[level][title] = (child, via)
        return memo[start]

    total = walk(entry, levels)
    path = []
    title, level = entry, levels
    while title is not None:
        path.append(title)
        child, via = best[level].get(title, (None, None))
        if via is not None:
            path.append(INDIRECT)
            level = via
        title = child
    on = set(path)
    notes = {
        'recursion': sorted(graph.name.get(t, t) for t in recursion if t in on),
        'unbounded': sorted(graph.name.get(t, t) for t in path if t in graph.dynamic),
        'assumed': sorted('%s (%d)' % (t, s) for t, s in unknown.items() if t in on),
        'unresolved': sorted(graph.name.get(t, t) for t in unresolved),
    }
    return total, path, notes, frame


def linked_functions(build_dir):
    """Names of the functions in the linked program, or None when nm is not at hand.

    The .ci files also describe what the linker dropped; paths through those
    functions do not exist.
    """
    cache = os.path.join(build_dir, 'CMakeCache.txt')
    nm = project = None
    if os.path.exists(cache):
        for line in open(cache, encoding='utf-8', errors='replace'):
            if line.startswith('CMAKE_NM:'):
                nm = line.split('=', 1)[1].strip()
            elif line.startswith('CMAKE_PROJECT_NAME:'):
                project = line.split('=', 1)[1].strip()
    elf = os.path.join(build_dir, (project or '') + '.elf')
    if not nm or not os.path.exists(nm) or not os.path.exists(elf):
        return None
    out = subprocess.run([nm, elf], capture_output=True, text=True).stdout
    names = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[1] in 'tTwW':
            names.add(parts[2])
    return names


def tasks_from_sources(source_dirs):
    found = {}
    for directory in source_dirs:
        for path in glob.glob(os.path.join(directory, '**', '*.c*'), recursive=True):
            with open(path, encoding='utf-8', errors='replace') as f:
                for m in TASK_RE.finditer(f.read()):
                    found[m.group(2)] = {'entry': m.group(1), 'stack': int(m.group(3))}
    return found


def read_sdkconfig(path):
    values = {}
    if os.path.exists(path):
        for line in open(path, encoding='utf-8', errors='replace'):
            m = re.match(r'^(CONFIG_\w+)=(.*)$', line.strip())
            if m:
                values[m.group(1)] = m.group(2).strip('"')
    return values


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('build_dir')
    ap.add_argument('--budget', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), 'stack_budget.json'))
    ap.add_argument('--sdkconfig', default=None)
    ap.add_argument('--task', default=None, help='only this task')
    ap.add_argument('-v', '--verbose', action='store_true', help='print the deepest path')
    ap.add_argument('--all-frames', action='store_true', help='with -v: also the frames under 48 bytes')
    ap.add_argument('--unresolved', action='store_true',
                    help='list the functions whose indirect calls the budget does not describe')
    args = ap.parse_args()

    project = os.path.dirname(os.path.abspath(args.budget))
    project = os.path.dirname(project)
    budget = json.load(open(args.budget, encoding='utf-8'))
    sdkconfig = read_sdkconfig(args.sdkconfig or os.path.join(project, 'sdkconfig'))

    graph = Graph()
    files = glob.glob(os.path.join(args.build_dir, 'esp-idf', '**', '*.ci'), recursive=True)
    if not files:
        print('check_stack: no .ci files under %s - is -fcallgraph-info=su set?' % args.build_dir)
        return 1
    for path in files:
        graph.load(path)
    linked = linked_functions(args.build_dir)
    if linked is None:
        print('check_stack: nm or the linked program not found, functions the linker dropped are counted too')
    else:
        for title in list(graph.size):
            # Static functions are "path:name"; clones are name$part$0 here and name.part.0 in the program.
            name = title.rsplit(':', 1)[-1].replace('$', '.')
            if name not in linked:
                del graph.size[title]
                graph.calls.pop(title, None)

    external_sizes = [(re.compile(p), s) for p, s in budget.get('external_frames', {}).items()]
    external_default = budget.get('external_frame_default', 64)
    context = budget.get('context_bytes', 512)
    reserve_percent = budget.get('reserve_percent', 20)
    indirect_levels = budget.get('indirect_levels', 3)
    # Functions that end the task (assert, abort): what they call is not counted.
    stop_at = [re.compile(p, re.M) for p in budget.get('stop_at', [])]
    # Linked but never called with this configuration: taken out of the graph.
    not_reached = [re.compile(p, re.M) for p in budget.get('not_reached', {}).get('functions', {})]
    for title in list(graph.size):
        if any(p.search(graph.text(title)) for p in not_reached):
            del graph.size[title]
            graph.calls.pop(title, None)
            graph.skipped.add(title)
    # Calls through pointers: per pattern of the calling function, the
    # functions it can reach that way. The first matching entry counts.
    indirect = []
    for entry in budget.get('indirect', []):
        compiled = [re.compile(t, re.M) for t in entry['reaches']]
        targets = []
        if compiled:
            for title in graph.name:
                text = graph.text(title)
                if any(c.search(text) for c in compiled):
                    targets.append(title)
        indirect.append((re.compile(entry['in'], re.M), targets, bool(entry.get('nested'))))

    created = tasks_from_sources([os.path.join(project, d) for d in budget.get('source_dirs', ['components', 'main'])])
    failed = False
    seen = set()
    print('%-8s %7s %7s %7s %5s  %s' % ('task', 'stack', 'needs', 'free', '', 'entry'))
    for name, spec in budget['tasks'].items():
        if args.task and name != args.task:
            continue
        seen.add(name)
        task = dict(created.get(name, {}))
        task.update({k: v for k, v in spec.items() if k in ('entry', 'stack')})
        stack = task.get('stack')
        if isinstance(stack, str):
            if stack.startswith('CONFIG_'):
                stack = int(sdkconfig.get(stack, 0))
            else:
                # "file:regex" - a number taken from a source line
                rel, pattern = stack.split(':', 1)
                text = open(os.path.join(project, rel), encoding='utf-8', errors='replace').read()
                m = re.search(pattern, text)
                stack = int(m.group(1)) if m else 0
        if not stack or 'entry' not in task:
            print('%-8s not found: no xTaskCreate(..., "%s", ...) in the sources and no entry/stack in the budget' % (name, name))
            failed = True
            continue
        entry = graph.find(task['entry'])
        if not entry:
            print('%-8s entry function %s not found in the call graph' % (name, task['entry']))
            failed = True
            continue

        need, path, notes, frame = deepest(graph, entry, external_sizes, external_default, stop_at, indirect,
                                           spec.get('indirect_levels', indirect_levels))
        need += context
        free = stack - need
        ok = free * 100 >= stack * reserve_percent
        failed = failed or not ok
        print('%-8s %7d %7d %7d %5s  %s' % (name, stack, need, free, 'ok' if ok else 'FAIL', task['entry']))
        if args.verbose or not ok:
            total = 0
            for title in path:
                size = frame(title)
                total += size
                if size >= 48 or title == INDIRECT or args.all_frames:
                    label = 'call through a pointer' if title == INDIRECT else graph.name.get(title, title)
                    if title not in graph.size and title != INDIRECT:
                        label = title + ' (assumed)'
                    print('           %5d %6d  %s' % (size, total, label[:110]))
            for key, text in (('recursion', 'recursion, counted once'),
                              ('unbounded', 'frame size not known at compile time'),
                              ('assumed', 'no call graph, frame assumed')):
                if notes[key]:
                    print('           %s: %s' % (text, ', '.join(notes[key])[:400]))
        if notes['unresolved']:
            print('           %d functions call through a pointer that the budget does not describe%s'
                  % (len(notes['unresolved']), ':' if args.unresolved else ' (--unresolved lists them)'))
            if args.unresolved:
                for name in notes['unresolved']:
                    print('             ' + name[:120])

    if not args.task:
        for name in sorted(set(created) - seen):
            print('%-8s created in the sources but missing in %s' % (name, os.path.basename(args.budget)))
            failed = True

    if failed:
        print('check_stack: FAILED - a task needs more stack than it has with a %d %% reserve '
              '(%d bytes for interrupts and context switches included)' % (reserve_percent, context))
        return 1
    print('check_stack: ok (reserve %d %%, %d bytes for interrupts and context switches included)'
          % (reserve_percent, context))
    return 0


if __name__ == '__main__':
    sys.exit(main())
