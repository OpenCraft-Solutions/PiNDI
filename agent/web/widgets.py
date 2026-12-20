"""Pieces the settings cards share: a select's options, longer help folded away, the CSRF field."""
from .util import esc


def options(choices, current):
    """A select's <option>s, the current value selected."""
    return "".join('<option value="%s"%s>%s</option>' % (esc(v), " selected" if v == current else "", label)
                   for v, label in choices)


def more(text):
    """Longer help, folded away until asked for."""
    return '<details class="more"><summary>More info</summary><p class="hint">%s</p></details>' % text


def csrf_field(csrf):
    """The hidden field every form sends back (the broker checks it)."""
    return '<input type="hidden" name="csrf" value="%s">' % csrf
