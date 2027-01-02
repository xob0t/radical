"""Exports FMOD Studio 2.01/2.03 banks into events.json ONLY (zero-transcode FSB5 path).

Game-agnostic shared exporter extracted from xob0t/rubinite-radical (adapted from xob0t/rubinite-vita,
MIT, (c) 2026 xob0t). Radical decodes FSB5 Vorbis subsounds directly from shipped .bank files via
Radical.Audio.CreateFsb5Clip(bankPath, subsoundIndex, stream). This tool reads .bank + *.strings.bank
files using pure Python stdlib and emits events.json for Radical.Fmod.FmodRuntime.

Per-game ports can supply optional expected count assertions (`expected={...}`) and a `post_build`
callback for game-specific cue rules or adjustments.
"""

import json
import os
import re
import struct
import sys
from collections import Counter
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))
import fmod_bank as fb  # noqa: E402

SILENT_DB = -60.0
DEFAULT_STREAM_MIN_SECONDS = 30.0
KIND = {"single": 0, "multi": 1, "scatterer": 2, "event": 3, "snapshot": 4, "command": 5}
DYN_KIND = {fb.DSP_COMPRESSOR: 0, fb.DSP_LIMITER: 1, fb.DSP_DISTORTION: 2}
EVENT_FILTERS = {3: "lowPass", 5: "highPass"}  # FMOD_DSP_TYPE_LOWPASS / HIGHPASS
DSP_SFX_REVERB = 19
DSP_GAIN = 7  # FMOD Studio's Gain effect (the fader DSP)
DSP_THREE_EQ = 28
# Mixer automation and snapshots share property IDs for volume (0) and filter cutoffs.
MIXER_CUTOFF = {"lowPass": 2, "highPass": 3}
# Further snapshot properties include a send's level (SNAP_SEND + the send's target bus) and a
# parameter of the bus's SFX reverb (SNAP_REVERB + FMOD's parameter index, 0..12).
SNAP_REVERB, SNAP_SEND = 1000, 2000
# FMOD's SFX Reverb on a 5.1 bus spreads its output over six channels, and stereo downmix gives ~3.1 dB less than the
# same reverb on a stereo bus. Radical's reverb is stereo, matched to FMOD's on a stereo bus.
SPEAKERS_51, REVERB_51_DB = 6, -3.1
REVERB_WET = 2 + 11  # the wet level's place in a reverb's [order, bypass, 13 parameters]
PROP_USED = (fb.PROP_VOLUME, fb.PROP_PITCH, fb.PROP_INTENSITY, fb.PROP_FADE)
PAN_PARAMS = {fb.DSP_PAN: (11, 12, 13, 23), fb.DSP_OBJECTPAN: (1, 2, 3, 10)}


def fmod_guid(raw: bytes):
    """FMOD.GUID's four ints (Data1..Data4) from a bank GUID (.NET byte order)."""
    return list(struct.unpack("<4i", raw))


def clip_path(bank: str, subsound: fb.Subsound):
    safe = re.sub(r"[^A-Za-z0-9_.-]+", "_", subsound.name).strip("_.")[:48] or "clip"
    return f'{re.sub(r"[^A-Za-z0-9]+", "", bank)}/{subsound.index:04d}_{safe}'


class Builder:
    """Converts a parsed FMOD Project into the flat indexed JSON structure read by Radical.Fmod.FmodRuntime."""

    def __init__(self, project: fb.Project, stream_min: float = DEFAULT_STREAM_MIN_SECONDS):
        self.p = project
        self.stream_min = stream_min
        self.clips, self.clip_index = [], {}
        self.instruments, self.instrument_index = [], {}
        self.buses, self.bus_index = [], {}
        self.params, self.param_index = [], {}
        self.events, self.event_index = [], {}
        self.snapshots, self.snapshot_index = [], {}
        self.banks = [b.name for b in project.banks]
        self.notes = Counter()
        self._snapshot_cache = {}
        self._event_buses = None
        self._controlled_targets = None
        self.sidechain_sources = {}
        self.mixed_sidechains = set()
        for bus_guid, bus in project.buses.items():
            for effect_guid in bus.effects:
                effect = project.effects.get(effect_guid)
                if effect and effect.kind == "sidechain" and not effect.bypass:
                    for target_guid in effect.sidechain_targets:
                        if target_guid in self.sidechain_sources:
                            self.mixed_sidechains.add(target_guid)
                        self.sidechain_sources[target_guid] = bus_guid
        self._bus_dyn_refs = []  # (dyn_dict, sender_bus_guid) resolved after all mixer buses exist
        # Resolve snapshot and global automation targets to their owning mixer buses.
        self.mixer_cutoffs = {}
        self.effect_bus = {}
        for bus_guid, bus in project.buses.items():
            for effect_guid in bus.effects:
                self.effect_bus[effect_guid] = bus_guid

    def path(self, guid):
        return self.p.path(guid)

    def clip(self, waveform_guid):
        w = self.p.waveforms[waveform_guid]
        key = (w.bank, w.subsound)
        if key not in self.clip_index:
            s = self.p.subsound(w)
            seconds = s.samples / s.rate if s.rate > 0 else 0.0
            stream = seconds >= self.stream_min
            self.clip_index[key] = len(self.clips)
            self.clips.append({
                "path": clip_path(w.bank, s),
                "bank": w.bank,
                "bankFile": f"{w.bank}.bank",
                "subsound": s.index,
                "name": s.name,
                "samples": s.samples,
                "rate": s.rate,
                "channels": s.channels,
                "stream": stream,
                "fmodStream": w.stream,
                "vorbisCrc": s.vorbis_crc,
            })
        return self.clip_index[key]

    def parameter(self, guid):
        if guid not in self.param_index:
            prm = self.p.parameters[guid]
            self.param_index[guid] = len(self.params)
            self.params.append({
                "name": prm.name,
                "guid": fmod_guid(guid),
                "minimum": prm.minimum,
                "maximum": prm.maximum,
                "defaultValue": prm.default,
                "global": prm.is_global,
                "discrete": bool(prm.flags & fb.PARAM_DISCRETE),
                "labeled": bool(prm.flags & fb.PARAM_LABELED),
                "distance": prm.kind == 1,
                "labels": prm.labels,
            })
        return self.param_index[guid]

    def _dynamics_entry(self, effect: fb.Effect, pre_fader: bool, order: int = 0):
        if effect.dsp == fb.DSP_DISTORTION and effect.params:
            return {
                "kind": DYN_KIND[fb.DSP_DISTORTION],
                "order": order,
                "preFader": pre_fader,
                "bypass": effect.bypass,
                "distortion": float(effect.params[0]),
                "useSidechain": False,
            }
        if effect.dsp == fb.DSP_COMPRESSOR and len(effect.params) >= 7:
            sc_raw = effect.params[5]
            use_sc = bool(
                isinstance(sc_raw, (bytes, bytearray))
                and len(sc_raw) >= 4
                and struct.unpack_from("<I", sc_raw, 0)[0] != 0
            )
            return {
                "kind": DYN_KIND[fb.DSP_COMPRESSOR],
                "order": order,
                "preFader": pre_fader,
                "bypass": effect.bypass,
                "threshold": float(effect.params[0]),
                "ratio": float(effect.params[1]),
                "attack": float(effect.params[2]),
                "release": float(effect.params[3]),
                "makeup": float(effect.params[4]),
                "ceiling": 0.0,
                "linked": bool(effect.params[6]),
                "useSidechain": use_sc,
                "sidechainBus": -1,
            }
        if effect.dsp == fb.DSP_LIMITER and len(effect.params) >= 4:
            return {
                "kind": DYN_KIND[fb.DSP_LIMITER],
                "order": order,
                "preFader": pre_fader,
                "bypass": effect.bypass,
                "threshold": 0.0,
                "ratio": 0.0,
                "attack": 0.0,
                "release": float(effect.params[0]),
                "makeup": float(effect.params[2]),
                "ceiling": float(effect.params[1]),
                "linked": bool(effect.params[3]),
                "useSidechain": False,
                "sidechainBus": -1,
            }
        return None

    def dynamics_for_bus(self, bus_guid, record_sidechain: bool = False):
        bus = self.p.buses.get(bus_guid)
        if bus is None:
            return []
        found = []
        for idx, effect_guid in enumerate(bus.effects):
            effect = self.p.effects.get(effect_guid)
            if not effect or effect.kind != "dsp" or effect.dsp not in DYN_KIND:
                continue
            entry = self._dynamics_entry(effect, idx < bus.prefader, idx)
            if entry is None:
                continue
            if record_sidechain and entry["useSidechain"] and effect_guid in self.sidechain_sources:
                self._bus_dyn_refs.append((entry, self.sidechain_sources[effect_guid]))
            found.append(entry)
        return found

    def event_owned(self, guid):
        """Whether a bus is one of an event's own (its master, input or a track), not the mixer's."""
        if self._event_buses is None:
            self._event_buses = {g for e in self.p.events.values() for g in (e.master_bus, e.input_bus, *e.tracks)}
        return guid in self._event_buses

    def bus_gains(self, guid):
        """(total dB, [(effect index, dB)]) of an event bus's Gain effects (FMOD's fader DSP), bypassed ones left out."""
        bus = self.p.buses.get(guid)
        found = []
        for idx, effect_guid in enumerate(bus.effects if bus else []):
            effect = self.p.effects.get(effect_guid)
            if effect and effect.kind == "dsp" and effect.dsp == DSP_GAIN and not effect.bypass and effect.params:
                if isinstance(effect.params[0], (int, float)):
                    found.append((idx, float(effect.params[0])))
        return sum(g for _, g in found), found

    def track_eq(self, tracks, first_send=None):
        """One static three-band EQ per source, following the placement up to (excluding) the master."""
        eq = None
        # A source EQ precedes every track bus. Moving it across dynamics changes
        # their input, and moving it across a send also filters the tapped signal.
        upstream = None
        for track in tracks:
            for guid in self.p.buses[track].effects:
                effect = self.p.effects.get(guid)
                if not effect or effect.bypass:
                    continue
                if guid == first_send:
                    upstream = "send"
                if effect.kind == "dsp" and effect.dsp in DYN_KIND:
                    upstream = "dynamics"
                if effect.kind != "dsp" or effect.dsp != DSP_THREE_EQ:
                    continue
                if self._controlled_targets is None:
                    self._controlled_targets = {c.target for c in self.p.controllers.values()}
                    self._controlled_targets.update(m.owner for m in self.p.modulators.values())
                    self._controlled_targets.update(t for s in self.p.snapshots.values() for t, *_ in s.entries)
                props = self.p.props.get(guid, {})
                if guid in self._controlled_targets or any(p.controllers or p.modulators for p in props.values()):
                    self.notes["placement EQ left out: controlled or modulated"] += 1
                    return None
                # PMEF stores three gains in dB, both crossovers in Hz, then the slope enum.
                values = effect.params
                if (len(values) != 6 or not all(type(v) in (int, float) for v in values)
                        or not all(-80 <= v <= 10 for v in values[:3])
                        or not 10 <= values[3] < values[4] <= 22000 or values[5] not in (0, 1, 2)):
                    self.notes["placement EQ left out: invalid parameters"] += 1
                    return None
                if not any(values[:3]):
                    continue
                if eq is not None:
                    self.notes["placement EQ left out: multiple active EQs"] += 1
                    return None
                if upstream:
                    self.notes[f"placement EQ left out: after track {upstream}"] += 1
                    return None
                eq = dict(lowDb=values[0], midDb=values[1], highDb=values[2],
                          lowHz=values[3], highHz=values[4], slope=int(values[5]))
        return eq

    def bus_sends(self, guid, fader_counts: bool):
        """An event bus's sends to mixer buses: (effect index, target bus, level dB, dB after the send on this bus)."""
        bus = self.p.buses.get(guid)
        if bus is None:
            return []
        _, gains = self.bus_gains(guid)
        found = []
        for idx, effect_guid in enumerate(bus.effects):
            effect = self.p.effects.get(effect_guid)
            if not effect or effect.kind != "send":
                continue
            if effect.bypass or effect.send_to not in self.p.buses:
                self.notes["event send left out (no target bus, or bypassed)"] += 1
                continue
            if self.event_owned(self.p.buses[effect.send_to].parent):
                self.notes["event send to the event's own return track left out"] += 1
                continue
            after = sum(g for i, g in gains if i > idx)
            if idx < bus.prefader and fader_counts:
                after += bus.volume
            found.append((idx, effect.send_to, float(effect.level), after))
        return found

    def reverb_offset(self, bus_guid):
        """dB to add to the wet level of an SFX reverb on this bus (see REVERB_51_DB)."""
        bus = self.p.buses.get(bus_guid)
        return REVERB_51_DB if bus is not None and bus.channels == SPEAKERS_51 else 0.0

    def sidechain_tap(self, guid):
        # One detector buffer per sender. Only split at the fader when all processing
        # precedes one final tap, with no intermediate effects or feedback to this bus.
        bus = self.p.buses[guid]
        taps = [(i, fx) for i, key in enumerate(bus.effects)
                if (fx := self.p.effects.get(key)) and fx.kind == "sidechain"
                and not fx.bypass and fx.sidechain_targets]
        if len(taps) == 1:
            i, fx = taps[0]
            ambiguous = any(t in bus.effects or t in self.mixed_sidechains for t in fx.sidechain_targets)
            if i == len(bus.effects) - 1 and not ambiguous:
                if i + 1 == bus.prefader:
                    return 1  # before own fader
                if i == bus.prefader:
                    return 2  # after own fader
        self.notes["sidechain left at legacy tap: unsupported effect order or multiple taps"] += 1
        return 0

    def mixer_bus(self, guid):
        if guid in self.bus_index:
            return self.bus_index[guid]
        bus = self.p.buses[guid]
        parent = self.mixer_bus(bus.parent) if bus.parent != fb.ZERO and bus.parent in self.p.buses else -1
        reverbs, sends, filters = [], [], {}
        for idx, effect_guid in enumerate(bus.effects):
            effect = self.p.effects.get(effect_guid)
            if effect and effect.kind == "dsp" and effect.dsp == DSP_SFX_REVERB and len(effect.params) >= 13:
                reverbs += [float(idx), 1.0 if effect.bypass else 0.0, *(float(v) for v in effect.params[:13])]
                reverbs[-15 + REVERB_WET] += self.reverb_offset(guid)
            elif effect and effect.kind == "dsp" and effect.dsp in EVENT_FILTERS:
                key = EVENT_FILTERS[effect.dsp]
                if effect.bypass:
                    continue
                if key in filters or len(effect.params) < 2 or not all(isinstance(x, (int, float)) for x in effect.params[:2]):
                    self.notes[f"duplicate or malformed mixer {key} left out"] += 1
                    continue
                filters[key] = {"cutoff": effect.params[0], "resonance": effect.params[1]}
                self.mixer_cutoffs[effect_guid] = MIXER_CUTOFF[key]
            elif effect and effect.kind == "dsp" and effect.dsp not in (
                fb.DSP_PAN, fb.DSP_OBJECTPAN, DSP_GAIN, *DYN_KIND
            ):
                self.notes[f"mixer effect left out: {fb.DSP_NAMES.get(effect.dsp, effect.dsp)}"] += 1
            elif effect and effect.kind == "plugin":
                self.notes["mixer plugin effect left out"] += 1
            elif effect and effect.kind == "send":
                if effect.send_to in self.p.buses and not effect.bypass:
                    sends.append((idx, effect.send_to, float(effect.level)))
                else:
                    self.notes["mixer send left out (no target bus, or bypassed)"] += 1
        dynamics = self.dynamics_for_bus(guid, record_sidechain=True)
        self.bus_index[guid] = len(self.buses)
        entry = {
            "path": self.path(guid),
            "guid": fmod_guid(guid),
            "parent": parent,
            "volume": bus.volume,
            "fader": bus.prefader,
            "dynamics": dynamics,
            "reverbs": reverbs,
            "sends": [],
            "sidechainSender": False,
            **filters,
        }
        self.buses.append(entry)
        for idx, target, level in sends:
            entry["sends"] += [float(idx), float(self.mixer_bus(target)), level]
        return self.bus_index[guid]

    def mixer_automation(self):
        # Mixer layouts have no event parameter slots. Bind after event export so
        # adding a bus curve doesn't renumber existing system parameters.
        for ctrl in self.p.controllers.values():
            if ctrl.prop == fb.PROP_VOLUME and ctrl.target in self.bus_index:
                owner, prop = ctrl.target, fb.PROP_VOLUME
            elif ctrl.prop == fb.PROP_EFFECT and ctrl.target in self.mixer_cutoffs:
                owner, prop = self.effect_bus[ctrl.target], self.mixer_cutoffs[ctrl.target]
            else:
                continue
            layout = self.p.layouts.get(ctrl.source)
            parameter = self.p.parameters.get(layout.parameter) if layout else None
            curve = self.p.curves.get(ctrl.curve)
            if not parameter or not parameter.is_global or not curve:
                self.notes["mixer automation without a global parameter or curve left out"] += 1
                continue
            points = fb.curve_points(curve, False)
            xs, ys, steps = mapped_curve(points, self.value_map(ctrl.target, ctrl.prop))
            self.buses[self.bus_index[owner]].setdefault("automation", []).append({
                "property": prop, "parameter": self.parameter(layout.parameter), "x": xs, "y": ys, "step": steps,
            })

    def prop(self, owner, index):
        return self.p.props.get(owner, {}).get(index)

    def value_map(self, owner, index):
        prop = self.prop(owner, index)
        return self.p.maps.get(prop.map) if prop else None

    def modulators(self, owner, index):
        prop = self.prop(owner, index)
        return [self.p.modulators[g] for g in (prop.modulators if prop else []) if g in self.p.modulators]

    def randomness(self, owner, index):
        return sum(m.values.get("amount", 0.0) for m in self.modulators(owner, index) if m.kind == fb.MOD_RANDOM)

    def envelope(self, owner):
        for m in self.modulators(owner, fb.PROP_VOLUME):
            if m.kind == fb.MOD_AHDSR and m.values:
                return m.values["attack"] / 1000.0, m.values["release"] / 1000.0
        return 0.0, 0.0

    def has_volume_automation(self, owner):
        prop = self.prop(owner, fb.PROP_VOLUME)
        return bool(prop and prop.controllers)

    def note_unread_modulators(self, owner):
        for prop in self.p.props.get(owner, {}).values():
            for g in prop.modulators:
                m = self.p.modulators.get(g)
                if m and m.kind not in (fb.MOD_AHDSR, fb.MOD_RANDOM):
                    self.notes[f"modulator kind {m.kind} left out"] += 1

    def instrument(self, guid):
        if guid in self.instrument_index:
            return self.instrument_index[guid]
        inst = self.p.instruments[guid]
        kind = inst.kind
        target = self.p.events.get(inst.event) if kind == "event" else None
        if target is not None and target.snapshot != fb.ZERO:
            kind = "snapshot"
        attack, release = self.envelope(guid)
        self.note_unread_modulators(guid)
        entry = {
            "kind": KIND[kind],
            "clip": -1,
            "children": [],
            "weights": [],
            "shuffle": inst.playlist_mode != 1,
            "loopCount": inst.loop_count,
            "volume": inst.volume,
            "pitch": inst.pitch,
            "volumeRandom": self.randomness(guid, fb.PROP_VOLUME),
            "pitchRandom": self.randomness(guid, fb.PROP_PITCH),
            "startOffset": inst.start_offset,
            "startOffsetRandom": self.randomness(guid, fb.PROP_START_OFFSET),
            "trim": inst.trim,
            "attack": attack,
            "release": release,
            "probability": inst.probability,
            "delayMin": inst.delay[0] / 1000.0,
            "delayMax": inst.delay[1] / 1000.0,
            "maxVoices": inst.max_voices if 0 < inst.max_voices < 0x7FFFFFFF else 0,
            "event": -1,
            "snapshot": -1,
            "intensity": inst.intensity,
            "intervalMin": 0.0,
            "intervalMax": 0.0,
            "spawnRate": 100.0,
            "spawnCount": 0,
        }
        index = len(self.instruments)
        self.instrument_index[guid] = index
        self.instruments.append(entry)
        if kind == "single":
            if inst.waveform in self.p.waveforms:
                entry["clip"] = self.clip(inst.waveform)
            else:
                self.notes["single instrument with missing waveform left out"] += 1
        elif kind in ("multi", "scatterer"):
            children, weights = [], []
            for child, weight in inst.playlist:
                if child in self.p.instruments:
                    children.append(self.instrument(child))
                    weights.append(weight)
            entry["children"] = children
            entry["weights"] = weights
            if kind == "scatterer":
                entry["intervalMin"] = inst.scatter["interval_min"]
                entry["intervalMax"] = inst.scatter["interval_max"]
                entry["spawnRate"] = inst.scatter["spawn_rate"]
                entry["spawnCount"] = inst.scatter["count"]
        elif kind == "event":
            if inst.event in self.p.events:
                entry["event"] = self.event(inst.event)
        elif kind == "snapshot":
            entry["snapshot"] = self.snapshot(target)
        elif kind == "command":
            self.notes["command instrument left out"] += 1
        return index

    def silent(self, guid):
        inst = self.p.instruments[guid]
        return inst.kind in ("single", "multi") and inst.volume <= SILENT_DB and not self.has_volume_automation(guid)

    def contains_snapshot(self, event_guid, visiting=None):
        if event_guid in self._snapshot_cache:
            return self._snapshot_cache[event_guid]
        if visiting is None:
            visiting = set()
        if event_guid in visiting:
            return False
        ev = self.p.events.get(event_guid)
        if ev is None:
            return False
        if ev.snapshot != fb.ZERO:
            self._snapshot_cache[event_guid] = True
            return True
        visiting.add(event_guid)
        try:
            tl = self.p.timelines.get(ev.timeline)
            inst_guids = [pl.instrument for pl in (tl.placements if tl else [])]
            for lg in ev.layouts:
                lo = self.p.layouts.get(lg)
                if lo:
                    inst_guids.extend(lo.instruments)
            seen_insts = set()
            stack = list(inst_guids)
            while stack:
                ig = stack.pop()
                if ig in seen_insts:
                    continue
                seen_insts.add(ig)
                sub = self.p.instruments.get(ig)
                if sub is None:
                    continue
                if sub.kind == "event":
                    if self.contains_snapshot(sub.event, visiting):
                        self._snapshot_cache[event_guid] = True
                        return True
                elif sub.playlist:
                    for child_guid, _ in sub.playlist:
                        stack.append(child_guid)
            if len(visiting) == 1:
                self._snapshot_cache[event_guid] = False
            return False
        finally:
            visiting.discard(event_guid)

    def chain(self, guid, stop):
        found = []
        while guid not in (stop, fb.ZERO) and len(found) < 16:
            bus = self.p.buses.get(guid)
            if bus is None or bus.kind != "GBSB":
                break
            found.append(guid)
            guid = bus.parent
        return found

    def conditions(self, condition: fb.Condition, slots):
        params, lows, highs, inverts, exclusive = [], [], [], [], []
        result = {"parameters": params, "minimum": lows, "maximum": highs}
        for op in condition.effective_ops():
            if op[0] == "parameter":
                if op[1] not in slots:
                    self.notes["condition on a parameter the event lacks"] += 1
                    continue
                if op[2] not in (0x5020, 0x5120, 0x5220, 0x5320):
                    self.notes[f"condition {op[2]:#x} approximated as a range"] += 1
                params.append(slots[op[1]])
                lows.append(op[3])
                highs.append(op[4])
                inverts.append(bool(op[2] & fb.COND_INVERT))
                exclusive.append(bool(op[2] & fb.COND_EXCLUSIVE_MAXIMUM))
            elif op[0] == "stopping":
                if result.get("stopping") and result.get("invertStopping", False) != op[1]:
                    raise ValueError("Contradictory FMOD stopping conditions")
                result["stopping"] = True
                if op[1]:
                    result["invertStopping"] = True
            elif op[0] == "join" and op[1] not in (0, 0x10):
                self.notes[f"condition group {op[1]:#x} approximated as conjunction"] += 1
            elif op[0] == "unknown":
                self.notes[f"unsupported condition word {op[1]:#x} left out"] += 1
        if params:
            # Even a closed range needs an explicit flag. Older data inferred the upper
            # bound from whether a parameter was discrete.
            result["exclusiveMaximum"] = exclusive
        if any(inverts):
            result["invert"] = inverts
        return result

    @staticmethod
    def validate_parameter_links(links):
        # Keep valid exports within the managed evaluator's recursion limit.
        for slot in links:
            seen = set()
            while slot in links:
                if slot in seen:
                    raise ValueError("Cyclic FMOD parameter links")
                if len(seen) >= 32:
                    raise ValueError("FMOD parameter chain exceeds 32 links")
                seen.add(slot)
                slot = links[slot]["source"]

    def event(self, guid):
        if guid in self.event_index:
            return self.event_index[guid]
        e = self.p.events[guid]
        index = len(self.events)
        self.event_index[guid] = index
        entry = {"path": self.path(guid), "guid": fmod_guid(guid)}
        self.events.append(entry)
        entry.update(self.event_body(e))
        return index

    def event_timing(self, timeline, placements, transitions):
        # Keep the scheduler's playable extent and voice-budget classification
        # independent of the public description of the authored timeline.
        length = max(
            [pl["start"] + pl["length"] for pl in placements]
            + [m.position + m.length for m in (timeline.markers if timeline else [])]
            + [t["end"] for t in transitions]
            + [0]
        )
        # Muted placements still occupy time. A transition fades in on the
        # destination timeline, even when its last instrument has already ended.
        description_length = max(
            [length]
            + [pl.start + pl.length for pl in (timeline.placements if timeline else [])]
            + [t["destination"] + t["fadeIn"] for t in transitions]
        )
        loops = description_loops = False
        for t in transitions:
            if t["destination"] <= t["start"]:
                loops |= not t["parameters"] and not t["stopping"]
                # A conditional return can repeat during playback. A return
                # that only fires when stopping cannot keep the event alive.
                description_loops |= not t["stopping"] or t.get("invertStopping", False)
        for pl in placements:
            inst = self.instruments[pl["instrument"]]
            if inst["loopCount"] != 0 or inst["kind"] in (KIND["scatterer"], KIND["snapshot"]):
                loops = description_loops = True
            elif inst["kind"] == KIND["event"] and inst["event"] >= 0:
                child = self.events[inst["event"]]
                loops |= not child.get("oneshot", True)
                # A finite timeline region bounds a nested event, even when
                # the child loops. Sheet instruments have no such boundary.
                if pl["sheet"] or pl["length"] == 0:
                    description_loops |= not child.get("descriptionOneshot", child.get("oneshot", True))

        fields = {"length": length, "oneshot": not loops}
        if description_length != length:
            fields["descriptionLength"] = description_length
        if description_loops != loops:
            fields["descriptionOneshot"] = not description_loops
        return fields

    def event_body(self, e: fb.Event):
        p = self.p
        timeline = p.timelines.get(e.timeline)
        master, input_bus = p.buses.get(e.master_bus), p.buses.get(e.input_bus)
        layouts = [p.layouts[g] for g in e.layouts if g in p.layouts]
        slots = {}
        for layout in layouts:
            if layout.parameter in p.parameters:
                slots.setdefault(layout.parameter, len(slots))
        param_guids = list(slots)
        params = [self.parameter(g) for g in param_guids]

        pan = next(
            (p.effects[g] for g in (master.effects if master else []) if g in p.effects and p.effects[g].dsp in PAN_PARAMS),
            None,
        )
        rolloff, min_distance, max_distance = 0, e.min_distance, e.max_distance
        if pan is not None:
            r, lo, hi, override = PAN_PARAMS[pan.dsp]
            if len(pan.params) > max(r, lo, hi):
                rolloff = int(pan.params[r] or 0)
                # Format 0x87 DSP_PAN has 22 params (no override flag); 0x92 has 24+ params with override at index 23.
                if len(pan.params) <= override or pan.params[override]:
                    min_distance, max_distance = float(pan.params[lo]), float(pan.params[hi])

        # The source mixer supports one resonant filter of each kind. Keep their
        # cutoff curves local to the event, separate from placement volume/fades.
        filters, filter_by_guid = {}, {}
        if master:
            for guid in master.effects:
                effect = p.effects.get(guid)
                if not effect or effect.kind != "dsp" or effect.bypass or effect.dsp not in EVENT_FILTERS:
                    continue
                key = EVENT_FILTERS[effect.dsp]
                if key in filters or len(effect.params) < 2 or not all(isinstance(x, (int, float)) for x in effect.params[:2]):
                    continue
                filters[key] = {"cutoff": effect.params[0], "resonance": effect.params[1]}
                filter_by_guid[guid] = filters[key]

        for bus_guid in [e.master_bus, *e.tracks]:
            bus = p.buses.get(bus_guid)
            for effect_guid in bus.effects if bus else []:
                effect = p.effects.get(effect_guid)
                if effect_guid in filter_by_guid:
                    continue
                if effect and effect.dsp == DSP_THREE_EQ and bus_guid != e.master_bus:
                    continue  # Count unsupported track EQs on retained placements below.
                if effect and effect.kind == "dsp" and effect.dsp not in (
                    *PAN_PARAMS, DSP_GAIN, *DYN_KIND
                ):
                    self.notes[f"event effect left out: {fb.DSP_NAMES.get(effect.dsp, effect.dsp)}"] += 1
                elif effect and effect.kind == "plugin":
                    self.notes["event plugin effect left out"] += 1
            self.note_unread_modulators(bus_guid)

        event_dynamics = self.dynamics_for_bus(e.master_bus)
        track_dynamics, track_dyn_index = [], {}

        def track_bus(dyn_track, sends):
            key = (dyn_track, tuple(sends))
            if key not in track_dyn_index:
                track_dyn_index[key] = len(track_dynamics)
                track_dynamics.append({
                    "dynamics": self.dynamics_for_bus(dyn_track) if dyn_track is not None else [],
                    "sends": list(sends),
                })
            return track_dyn_index[key]

        attack, release = self.envelope(e.master_bus)
        ctrl_sources = [(c, -1) for c in (timeline.controllers if timeline else [])]
        ctrl_sources += [
            (c, slots[layout.parameter])
            for layout in layouts
            if layout.parameter in slots
            for c in layout.controllers
        ]
        # In FMOD Studio, a PROP_VOLUME automation curve gives the absolute dB of its target fader rather than an
        # offset on top of the target's static volume. Exclude any volume-automated target's static volume so
        # FmodInstance (which sums static volume + curve value) does not double-count it.
        automated_vol_targets = set()
        for controller_guid, _ in ctrl_sources:
            controller = p.controllers.get(controller_guid)
            if controller is not None and controller.prop == fb.PROP_VOLUME and controller.curve in p.curves:
                automated_vol_targets.add(controller.target)

        placements, controllers_for = [], {}
        sources = [
            (pl.instrument, pl.start, pl.length, pl.asynchronous, False)
            for pl in (timeline.placements if timeline else [])
        ]
        sources.extend((g, 0, 0, True, True) for layout in layouts for g in layout.instruments)

        for inst_guid, start, length, asynchronous, sheet in sources:
            inst = p.instruments.get(inst_guid)
            if inst is None:
                continue
            if inst.kind == "command":
                self.notes["command instrument left out"] += 1
                continue
            if self.silent(inst_guid):
                self.notes["silent instrument left out"] += 1
                continue
            tracks = self.chain(inst.bus, e.master_bus)
            track_db = sum(p.buses[t].volume for t in tracks if t not in automated_vol_targets)
            track_db += sum(self.bus_gains(t)[0] for t in tracks)
            if inst_guid in automated_vol_targets:
                track_db -= inst.volume
            if (
                (inst.kind in ("single", "multi") or (inst.kind == "event" and not self.contains_snapshot(inst.event)))
                and track_db + inst.volume <= SILENT_DB
                and not any(self.has_volume_automation(g) for g in [inst_guid, *tracks, e.master_bus, e.input_bus])
            ):
                self.notes["instrument on a muted track left out"] += 1
                continue
            dyn_track = next((t for t in tracks if self.dynamics_for_bus(t)), None)
            sends = []
            first_send = None
            for k, t in enumerate(tracks):
                for order, target, level_db, after_db in self.bus_sends(t, t not in automated_vol_targets):
                    after_db += sum(
                        (p.buses[u].volume if u not in automated_vol_targets else 0.0) + self.bus_gains(u)[0]
                        for u in tracks[k + 1:]
                    )
                    if first_send is None and level_db - after_db > -80:  # FmodRuntime.Decibels
                        first_send = p.buses[t].effects[order]
                    sends += [self.mixer_bus(target), level_db - after_db]
            track_dyn = track_bus(dyn_track, sends) if dyn_track is not None or sends else -1
            placement_entry = {
                "instrument": self.instrument(inst_guid),
                "start": start,
                "length": length,
                "async": asynchronous or sheet,
                "sheet": sheet,
                "volume": track_db,
                "trackDynamics": track_dyn,
                "automation": [],
                **self.conditions(inst.trigger, slots),
            }
            eq = self.track_eq(tracks, first_send)
            if eq is not None and inst.kind == "event":
                # StartChild runs another event, whose voices bind its own placements.
                self.notes["placement EQ left out: nested event instrument"] += 1
            elif eq is not None:
                placement_entry["threeBandEq"] = eq
            placements.append(placement_entry)
            controllers_for[len(placements) - 1] = {inst_guid, *tracks, e.master_bus, e.input_bus}

        markers, marker_at = [], {}
        for m in timeline.markers if timeline else []:
            marker_at[m.guid] = m.position
            if m.name:
                entry = {"name": m.name, "position": m.position}
                if m.region:
                    entry["region"] = True
                markers.append(entry)

        transitions = []
        for t in timeline.transitions if timeline else []:
            if t.destination not in marker_at:
                self.notes["transition to no marker left out"] += 1
                continue
            unit, count = t.quantization
            transition_entry = {
                "start": t.start,
                "end": t.end,
                "destination": marker_at[t.destination],
                "stopping": False,
                **self.conditions(t.condition, slots),
                "quantization": unit,
                "quantizationCount": count,
                "chance": t.chance,
                "fadeOut": t.timeline.fade_out if t.timeline else 0,
                "fadeIn": t.timeline.fade_in if t.timeline else 0,
            }
            transitions.append(transition_entry)
            if t.timeline and t.timeline.placements:
                self.notes["transition timeline instruments left out"] += 1

        parameter_links = {}
        automation = []
        for controller_guid, slot in ctrl_sources:
            controller = p.controllers.get(controller_guid)
            curve = p.curves.get(controller.curve) if controller else None
            if controller is None or curve is None:
                continue
            # A driven parameter belongs to the event, not an individual placement.
            target = None
            if controller.prop == fb.PROP_PARAMETER and slot >= 0 and curve and controller.target in slots:
                if not p.parameters[controller.target].is_global:
                    target = slots[controller.target]
            cutoff = filter_by_guid.get(controller.target) if controller.prop == fb.PROP_EFFECT else None
            if target is None and cutoff is None and controller.prop not in PROP_USED:
                self.notes[f"automation of property {controller.prop} left out"] += 1
                continue
            points = fb.curve_points(curve, slot < 0)
            value_map = self.value_map(controller.target, controller.prop)
            xs, ys, steps = mapped_curve(points, value_map)
            if len(xs) > len(points):
                self.notes["automation segments split at their property map's corners"] += 1
            if target is not None:
                if target in parameter_links:
                    raise ValueError(f"Multiple drivers for FMOD parameter slot {target}")
                parameter_links[target] = {"source": slot, "target": target, "x": xs, "y": ys, "step": steps}
                continue
            if controller.prop == fb.PROP_INTENSITY:
                ys = [y / 100.0 if value_map and max(abs(v) for v in ys) > 1.5 else y for y in ys]
            a = len(automation)
            automation.append({"property": controller.prop, "parameter": slot, "x": xs, "y": ys, "step": steps})
            if cutoff is not None:
                cutoff["automation"] = a
                continue
            hit = False
            for i, targets in controllers_for.items():
                if controller.target in targets:
                    placements[i]["automation"].append(a)
                    hit = True
            if not hit:
                self.notes["automation of an object no instrument plays through"] += 1

        self.validate_parameter_links(parameter_links)
        tempos = [
            {
                "position": t.position,
                "bpm": t.bpm,
                "upper": t.upper,
                "lower": t.lower,
            }
            for t in (timeline.tempos if timeline else [])
        ]
        master_vol = 0.0 if e.master_bus in automated_vol_targets else (master.volume if master else 0.0)
        input_vol = 0.0 if e.input_bus in automated_vol_targets else (input_bus.volume if input_bus else 0.0)
        master_gain, _ = self.bus_gains(e.master_bus)
        master_sends = []
        for _, target, level_db, after_db in self.bus_sends(e.master_bus, e.master_bus not in automated_vol_targets):
            master_sends += [self.mixer_bus(target), level_db - after_db - input_vol]
        return {
            "banks": [self.banks.index(b) for b in e.banks],
            "bus": self.mixer_bus(p.buses[e.input_bus].parent) if input_bus and input_bus.parent in p.buses else -1,
            "volume": master_vol + input_vol + master_gain,
            "pitch": master.pitch if master else 0.0,
            "volumeRandom": self.randomness(e.master_bus, fb.PROP_VOLUME),
            "pitchRandom": self.randomness(e.master_bus, fb.PROP_PITCH),
            "attack": attack,
            "release": release,
            "is3D": pan is not None,
            "rolloff": rolloff,
            "minDistance": min_distance,
            "maxDistance": max_distance,
            "maxInstances": e.max_instances if 0 < e.max_instances < 0x7FFFFFFF else 0,
            "cooldown": e.cooldown,
            "priority": e.priority,
            **self.event_timing(timeline, placements, transitions),
            # Studio reports authored streaming, including instruments omitted
            # from playback. Clip loading still follows the port's size policy.
            "descriptionStream": any(
                p.waveforms[g].stream for g in p.event_waveforms(e) if g in p.waveforms
            ),
            "snapshot": -1,
            "parameters": params,
            **({"parameterLinks": list(parameter_links.values())} if parameter_links else {}),
            "placements": placements,
            "markers": markers,
            "transitions": transitions,
            "tempos": tempos,
            "automation": automation,
            **filters,
            "dynamics": event_dynamics,
            "sends": master_sends,
            "trackDynamics": track_dynamics,
        }

    def snapshot(self, event: fb.Event):
        if event.snapshot in self.snapshot_index:
            return self.snapshot_index[event.snapshot]
        snap = self.p.snapshots[event.snapshot]
        buses, props, values = [], [], []
        for target, prop, value, _ in snap.entries:
            effect = self.p.effects.get(target)
            owner = self.effect_bus.get(target)
            if target in self.p.buses and prop in (fb.PROP_VOLUME, fb.PROP_PITCH):
                buses.append(self.mixer_bus(target))
                props.append(prop)
                values.append(value)
            elif effect and owner and effect.kind == "send" and prop == fb.PROP_VOLUME and effect.send_to in self.p.buses:
                buses.append(self.mixer_bus(owner))
                props.append(SNAP_SEND + self.mixer_bus(effect.send_to))
                values.append(value)
            elif (effect and owner and effect.kind == "dsp" and effect.dsp in EVENT_FILTERS and
                  prop == fb.PROP_EFFECT and not self.event_owned(owner)):
                # A snapshot can be the first reference to an unnamed mixer bus.
                bus = self.mixer_bus(owner)
                if target not in self.mixer_cutoffs:
                    self.notes["snapshot entry on an omitted mixer filter left out"] += 1
                    continue
                buses.append(bus)
                props.append(self.mixer_cutoffs[target])
                values.append(value)
            elif effect and owner and effect.kind == "dsp" and effect.dsp == DSP_SFX_REVERB and 0 <= prop - fb.PROP_EFFECT < 13:
                buses.append(self.mixer_bus(owner))
                props.append(SNAP_REVERB + prop - fb.PROP_EFFECT)
                values.append(value + (self.reverb_offset(owner) if prop - fb.PROP_EFFECT == 11 else 0.0))
            else:
                self.notes["snapshot entry on another effect left out"] += 1
        index = len(self.snapshots)
        self.snapshot_index[event.snapshot] = index
        self.snapshots.append({
            "path": self.path(event.guid),
            "priority": snap.priority,
            "intensity": snap.intensity / 100.0,
            "buses": buses,
            "properties": props,
            "values": values,
        })
        return index

    def vca_assignments(self):
        """Resolve VCA-to-VCA edges into bus targets so existing mixers can apply the parent gain."""
        resolved = {}
        visiting = set()

        def expand(guid):
            if guid in resolved:
                return resolved[guid]
            if guid in visiting:
                raise ValueError("Cyclic FMOD VCA assignments")
            visiting.add(guid)
            direct, inherited = [], set()
            for target in dict.fromkeys(self.p.vcas[guid].buses):
                if target in self.p.buses:
                    direct.append(self.mixer_bus(target))
                elif target in self.p.vcas:
                    inherited.update(expand(target))
                else:
                    self.notes["VCA assignment left out (missing target)"] += 1

            # Buses already inherit their parent's gain. Collapse overlaps introduced
            # by VCA nesting but retain multiple explicit levels on a direct VCA.
            covered = inherited.union(direct)
            targets = []
            for index in [*direct, *sorted(inherited.difference(direct))]:
                parent = self.buses[index]["parent"]
                ancestors = inherited if index in direct else covered
                while parent >= 0 and parent not in ancestors:
                    parent = self.buses[parent]["parent"]
                if parent < 0:
                    targets.append(index)
            visiting.remove(guid)
            resolved[guid] = targets
            return targets

        return [expand(guid) for guid in self.p.vcas]

    def build(self):
        p = self.p
        for guid, path in sorted(p.strings.items(), key=lambda kv: kv[1]):
            if path.startswith("bus:/") and guid in p.buses:
                self.mixer_bus(guid)
        for dyn_entry, sender_guid in self._bus_dyn_refs:
            if sender_guid in self.p.buses:
                sender_idx = self.mixer_bus(sender_guid)
                dyn_entry["sidechainBus"] = sender_idx
                sender = self.buses[sender_idx]
                if not dyn_entry["bypass"] and not sender["sidechainSender"]:
                    sender["sidechainSender"] = True
                    tap = self.sidechain_tap(sender_guid)
                    if tap:
                        sender["sidechainTap"] = tap
        for guid, path in sorted(p.strings.items(), key=lambda kv: kv[1]):
            if guid in p.events and path.startswith(("event:/", "snapshot:/")):
                index = self.event(guid)
                if p.events[guid].snapshot != fb.ZERO:
                    self.events[index]["snapshot"] = self.snapshot(p.events[guid])
        for guid in p.parameters:
            self.parameter(guid)
        vcas = [
            {
                "path": self.path(v.guid),
                "guid": fmod_guid(v.guid),
                "volume": v.volume,
                "buses": assignments,
            }
            for v, assignments in zip(p.vcas.values(), self.vca_assignments())
        ]
        self.mixer_automation()
        return {
            "banks": self.banks,
            "events": self.events,
            "snapshots": self.snapshots,
            "buses": self.buses,
            "vcas": vcas,
            "parameters": self.params,
            "instruments": self.instruments,
            "clips": self.clips,
        }


def mapped_curve(points, value_map):
    if not value_map:
        return [p[0] for p in points], [p[1] for p in points], [p[3] == 3 for p in points]
    corners = [x for x, _ in value_map]
    xs, ys, steps = [], [], []
    for i, (x, raw, _, kind) in enumerate(points):
        xs.append(x)
        ys.append(fb.map_value(value_map, raw))
        steps.append(kind == 3)
        if kind == 3 or i + 1 == len(points):
            continue
        x1, raw1 = points[i + 1][0], points[i + 1][1]
        if x1 <= x or raw1 == raw:
            continue
        lo, hi = min(raw, raw1), max(raw, raw1)
        inner = sorted((c for c in corners if lo < c < hi), reverse=raw1 < raw)
        for c in inner:
            xs.append(x + (x1 - x) * (c - raw) / (raw1 - raw))
            ys.append(fb.map_value(value_map, c))
            steps.append(False)
    return xs, ys, steps


def _expect(actual, expected, what):
    if actual != expected:
        raise ValueError(f"{what}: got {actual}, expected {expected}")


def verify_expected_counts(data: dict, project: fb.Project, expected: dict[str, int]):
    """Assert per-game bank/event/subsound counts against an expected dict."""
    named = [e for e in data["events"] if e["path"].startswith("event:/")]
    actuals = {
        "banks": (len(project.banks), "FMOD banks read"),
        "subsounds": (project.total_subsounds(), "FSB5 subsounds read"),
        "setup_crcs": (len(project.vorbis_setup_crcs()), "FSB5 Vorbis setup CRCs"),
        "events": (len(named), "FMOD events read"),
        "snapshots": (len(data["snapshots"]), "FMOD snapshots read"),
        "buses": (len(data["buses"]), "FMOD buses read"),
        "parameters": (len(data["parameters"]), "FMOD parameters read"),
        "clips": (len(data["clips"]), "FMOD clips played by events"),
        "vcas": (len(data["vcas"]), "FMOD VCAs read"),
    }
    for key, want in expected.items():
        if key not in actuals:
            raise ValueError(f"Unknown expected count key {key!r} (valid: {', '.join(sorted(actuals))})")
        actual, label = actuals[key]
        _expect(actual, want, label)


def export_events(
    banks_dir: Path,
    stream_min: float | None = None,
    fsb5_key: bytes | str | None = None,
    fsb5_key_env: str | None = None,
    unity_data_dir: Path | None = None,
    expected: dict[str, int] | None = None,
    post_build=None,
    verify_maps: bool = True,
):
    """Parse all .bank files in banks_dir and return (data_dict, notes_counter, project).

    Optional hooks:
      - `fsb5_key` / `fsb5_key_env` / `unity_data_dir`: decrypts encrypted FSB5 SND chunks in-memory
        without ever printing, logging, or writing the key.
      - `post_build(data, project, notes)`: optional per-game cue rules / transform callback.
      - `expected`: optional dict of count assertions (banks, subsounds, setup_crcs, events, snapshots,
        buses, parameters, clips, vcas).
    """
    if stream_min is None:
        stream_min = float(os.environ.get("RADICAL_FMOD_STREAM_MIN") or DEFAULT_STREAM_MIN_SECONDS)
    key = fb.resolve_fsb5_key(fsb5_key=fsb5_key, fsb5_key_env=fsb5_key_env, unity_data_dir=unity_data_dir)
    project = fb.Project.from_folder(Path(banks_dir), fsb5_key=key)
    if verify_maps and project.maps:
        expected_maps = (fb.PITCH_MAP, fb.VOLUME_MAP)
        if not any(
            any(
                len(m) == len(expected_map)
                and all(abs(a - c) + abs(b - d) < 1e-3 for (a, b), (c, d) in zip(m, expected_map, strict=True))
                for expected_map in expected_maps
            )
            for m in project.maps.values()
        ):
            raise ValueError("No pitch/volume map matching fmod_bank.PITCH_MAP or VOLUME_MAP in banks")

    builder = Builder(project, stream_min=stream_min)
    data = builder.build()
    if post_build is not None:
        post_build(data, project, builder.notes)
    if expected:
        verify_expected_counts(data, project, expected)

    return data, builder.notes, project


def write_events_json(
    banks_dir: Path,
    out_path: Path,
    indent: int | None = None,
    stream_min: float | None = None,
    fsb5_key: bytes | str | None = None,
    fsb5_key_env: str | None = None,
    unity_data_dir: Path | None = None,
    expected: dict[str, int] | None = None,
    post_build=None,
    verify_maps: bool = True,
):
    """Export events.json only (no WAV decoding) to out_path and return (data, notes, project)."""
    data, notes, project = export_events(
        banks_dir,
        stream_min=stream_min,
        fsb5_key=fsb5_key,
        fsb5_key_env=fsb5_key_env,
        unity_data_dir=unity_data_dir,
        expected=expected,
        post_build=post_build,
        verify_maps=verify_maps,
    )
    out_path = Path(out_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    if indent is None:
        text = json.dumps(data, separators=(",", ":"), sort_keys=True)
    else:
        text = json.dumps(data, indent=indent, sort_keys=True) + "\n"
    out_path.write_text(text, encoding="utf-8", newline="\n")
    return data, notes, project


def main():
    import argparse

    parser = argparse.ArgumentParser(description="Export FMOD Studio 2.01/2.03 banks to events.json (zero-transcode FSB5).")
    parser.add_argument("--banks", type=Path, required=True, help="StreamingAssets folder containing .bank files")
    parser.add_argument("--out", "--json", dest="out", type=Path, help="Write events.json to this path")
    parser.add_argument("--no-write", action="store_true", help="Inspect banks and print stats without writing events.json")
    parser.add_argument("--indent", type=int, default=None, help="Pretty-print JSON with this indent (default compact)")
    parser.add_argument("--stream-min", type=float, default=None, help="Stream threshold in seconds (default 30)")
    parser.add_argument("--fsb5-key-env", help="Environment variable holding optional FSB5 encryption key")
    parser.add_argument("--unity-data-dir", type=Path, help="Unity *_Data folder (reads FMODStudioSettings.EncryptionKey in-memory)")
    parser.add_argument("--expect", action="append", default=[], help="Count assertion KEY=VALUE (repeatable)")
    args = parser.parse_args()

    expected = {}
    for item in args.expect:
        k, sep, v = item.partition("=")
        if not sep or not v.isdigit():
            parser.error(f"Invalid --expect {item!r}; use KEY=INT")
        expected[k] = int(v)

    out_path = None if args.no_write else args.out
    if out_path is not None:
        data, notes, project = write_events_json(
            args.banks,
            out_path,
            indent=args.indent,
            stream_min=args.stream_min,
            fsb5_key_env=args.fsb5_key_env,
            unity_data_dir=args.unity_data_dir,
            expected=expected or None,
        )
    else:
        data, notes, project = export_events(
            args.banks,
            stream_min=args.stream_min,
            fsb5_key_env=args.fsb5_key_env,
            unity_data_dir=args.unity_data_dir,
            expected=expected or None,
        )

    events = [e for e in data["events"] if e["path"].startswith("event:/")]
    streamed = sum(1 for c in data["clips"] if c["stream"])
    markers = sum(len(e["markers"]) for e in data["events"])
    tempos = sum(len(e["tempos"]) for e in data["events"])
    crcs = project.vorbis_setup_crcs()
    print(
        f"{len(project.banks)} banks, {project.total_subsounds()} FSB5 subsounds ({len(crcs)} setup CRCs), "
        f"{len(events)} events, {len(data['snapshots'])} snapshots, {len(data['buses'])} buses, "
        f"{len(data['vcas'])} VCAs, {len(data['parameters'])} parameters, {len(data['instruments'])} instruments, "
        f"{len(data['clips'])} clips ({streamed} streamed), {markers} markers, {tempos} tempos"
    )
    if out_path is not None:
        print(f"wrote {out_path} ({out_path.stat().st_size // 1024} KB)")


if __name__ == "__main__":
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    main()
