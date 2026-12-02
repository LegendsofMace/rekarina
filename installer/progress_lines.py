"""RecompLauncher's progress lines (installer.oot --progress-lines): the setup's events (events.py) read back as
"progress <0-1> <text>" lines on stdout, the form RecompLauncher's setup screen shows while its setup step runs
(RecompLauncher's docs/DEVELOPERS.md, "Setup Step"). The fraction is the window's own: each step weighs its estimate
(the "eta" event, eta.py) and a running step counts its share by eta.step_fraction. The text is the English of the
step or the phase (text/en.json). The JSON events still go to the setup's log file, as for the window.

The end: "progress 1 Already built" when the plan ran nothing but the dump's check (a new release that changes
nothing the folder was built from: RecompLauncher runs the step after every new release), "progress 1 Done" after a
build, and on a failure the reason as the last line, which RecompLauncher shows with its exit code."""
import json
import sys

from . import eta
from .events import load_catalog, render


class ProgressLines:
    """A stream for Reporter(out=...): takes the reporter's JSON lines and writes progress lines to out."""

    def __init__(self, out=None):
        self.out = out or sys.stdout
        self.catalog = load_catalog()
        self.steps = []        # the step ids in order (start)
        self.weights = {}      # step id -> its estimate in seconds (eta)
        self.finished = set()  # steps done or skipped
        self.planned = None    # the steps the plan runs (plan)
        self.current = None
        self.seen = []         # the phases the running step reported
        self.inside = 0.0      # the running step's share behind it
        self.reasons = []      # the errors' text, the last one printed at a failed end
        self.pending = ''

    def write(self, text):
        self.pending += text
        while '\n' in self.pending:
            line, self.pending = self.pending.split('\n', 1)
            if line.strip():
                try:
                    self.event(json.loads(line))
                except ValueError:
                    pass
        return len(text)

    def flush(self):
        self.out.flush()

    def weight(self, step):
        return max(float(self.weights.get(step) or 1.0), 1.0)

    def fraction(self):
        total = sum(self.weight(s) for s in self.steps) or 1.0
        done = sum(self.weight(s) for s in self.finished)
        if self.current and self.current not in self.finished:
            done += self.weight(self.current) * self.inside
        return max(0.0, min(1.0, done / total))

    def line(self, text, value=None):
        value = self.fraction() if value is None else value
        self.out.write(f'progress {value:.3f} {" ".join(text.split())}\n')
        self.out.flush()

    def event(self, e):
        kind = e.get('type')
        if kind == 'start':
            self.steps = list(e.get('steps') or [])
        elif kind == 'eta':
            for step, est in (e.get('steps') or {}).items():
                self.weights[step] = est.get('seconds') if isinstance(est, dict) else est
        elif kind == 'plan':
            self.planned = list(e.get('run') or [])
        elif kind == 'step':
            step, state = e.get('step'), e.get('state')
            if state == 'started':
                self.current, self.seen, self.inside = step, [], 0.0
            elif state in ('done', 'skipped'):
                self.finished.add(step)
            self.line(render(self.catalog, 'step.' + str(step)))
        elif kind == 'progress':
            step, phase = e.get('step'), e.get('phase')
            if phase not in self.seen:
                self.seen.append(phase)
            share = eta.step_fraction(step, phase, e.get('done'), e.get('total'), self.seen)
            if share is not None:
                self.inside = share
            text = render(self.catalog, f'phase.{step}.{phase}')
            if e.get('total'):
                text += f' ({e.get("done")} of {e["total"]})'
            self.line(text)
        elif kind == 'error':
            self.reasons.append(render(self.catalog, str(e.get('id')), e.get('params')))
        elif kind == 'end':
            result = e.get('result')
            if result == 'ok':
                built = self.planned is not None and len(self.planned) <= 1
                self.line('Already built' if built else 'Done', 1.0)
            elif self.reasons:
                self.out.write(' '.join(self.reasons[-1].split()) + '\n')   # the reason last
                self.out.flush()
