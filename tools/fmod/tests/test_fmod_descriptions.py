"""Authored Studio descriptions and the corresponding playable timeline."""

import unittest

from test_fmod_bank import _guid, fb, fr


class EventDescriptionTests(unittest.TestCase):
    def setUp(self):
        bank = fb.Bank("Synthetic", _guid(1), [], 15)
        self.p = fb.Project([bank], bank.strings, {k: getattr(bank, k) for k in fb.KINDS})
        self.parent = self.add_event(2)
        self.timeline = self.p.timelines[self.parent.timeline]

    def add_event(self, n):
        guid, timeline = _guid(n), _guid(n + 1)
        self.p.strings[guid] = f"event:/Test{n}"
        self.p.timelines[timeline] = fb.Timeline(timeline, [], [], [], [], [], [])
        self.p.events[guid] = fb.Event(guid, fb.ZERO, timeline, fb.ZERO, fb.ZERO, 0, [], 0, 0, [], [], 0, 0, {})
        return self.p.events[guid]

    def export(self):
        return fr.Builder(self.p).build()["events"][0]

    def test_muted_placement_extends_description_without_exporting_a_voice(self):
        bus, sound, wave = map(_guid, (10, 11, 12))
        self.p.waveforms[wave] = fb.Waveform(wave, "Synthetic", 0, 2, 0)
        self.p.buses[bus] = fb.Bus(bus, "GBSB", fb.ZERO, 2, [], 0, -80, 0, [], 0)
        self.p.instruments[sound] = fb.Instrument(
            sound, "single", self.parent.guid, 0, 0, 0, 100, (0, 0), 0, bus, 2, 0, 0, fb.Condition([]), {},
            waveform=wave)
        self.timeline.placements.append(fb.Placement(sound, 24000, 48000, False))
        for track_db, instrument_db in [(-80, 0), (0, -80)]:
            self.p.buses[bus].volume = track_db
            self.p.instruments[sound].volume = instrument_db
            data = fr.Builder(self.p).build()
            event = data["events"][0]
            self.assertEqual((event["length"], event["descriptionLength"]), (0, 72000))
            self.assertTrue(event["descriptionStream"])
            self.assertEqual((event["placements"], data["instruments"], data["clips"]), ([], [], []))

    def test_stream_mode_is_independent_of_clip_loading_policy(self):
        wave, sound = _guid(10), _guid(11)
        self.p.banks[0].subsounds.append(fb.Subsound(0, "Tone", 48000, 2, 48000))
        self.p.instruments[sound] = fb.Instrument(
            sound, "single", self.parent.guid, 0, 0, 0, 100, (0, 0), 0, fb.ZERO, 2, 0, 0, fb.Condition([]), {},
            waveform=wave)
        self.timeline.placements.append(fb.Placement(sound, 0, 48000, False))
        for mode, threshold in [(2, 30), (1, 0)]:
            self.p.waveforms[wave] = fb.Waveform(wave, "Synthetic", 0, mode, 0)
            data = fr.Builder(self.p, stream_min=threshold).build()
            self.assertEqual(data["events"][0]["descriptionStream"], mode == 2)
            self.assertEqual(data["clips"][0]["stream"], threshold == 0)

    def test_destination_fade_extends_description_only_past_existing_end(self):
        marker = fb.Marker(_guid(10), 48000, "", 0)
        self.timeline.markers.append(marker)
        fade = fb.TransitionTimeline(96000, [], 96000, 12000, [], [], b"")
        self.timeline.transitions.append(fb.Transition(
            _guid(11), marker.guid, 0, 24000, fb.Condition([]), (0, 0), 100, 1, fade))
        event = self.export()
        self.assertEqual((event["length"], event["descriptionLength"]), (48000, 60000))
        self.assertTrue(event["oneshot"])
        self.assertNotIn("descriptionOneshot", event)
        marker.length = 24000
        event = self.export()
        self.assertEqual(event["length"], 72000)
        self.assertNotIn("descriptionLength", event)

    def test_only_returns_possible_during_playback_prevent_oneshot(self):
        marker, parameter, layout = map(_guid, (10, 11, 12))
        self.p.parameters[parameter] = fb.Parameter(parameter, "Gate", 0, 0, 0, 1, 0, 0, [])
        self.p.layouts[layout] = fb.Layout(layout, parameter, [], [], 0)
        self.parent.layouts.append(layout)
        self.timeline.markers.append(fb.Marker(marker, 0, "", 0))
        cond = fb.Condition([])
        self.timeline.transitions.append(fb.Transition(
            _guid(13), marker, 48000, 48000, cond, (0, 0), 100, 2, None))
        for op, expected in [
            (("parameter", parameter, 0x5020, 0, 1), False),
            (("stopping", True), False),
            (("stopping", False), True),
        ]:
            cond.ops = [op]
            event = self.export()
            self.assertTrue(event["oneshot"])
            self.assertEqual(event.get("descriptionOneshot", event["oneshot"]), expected)

    def test_bounded_child_does_not_make_the_parent_loop(self):
        child = self.add_event(4)
        timeline = self.p.timelines[child.timeline]
        marker, sound = _guid(10), _guid(11)
        timeline.markers.append(fb.Marker(marker, 0, "", 0))
        timeline.transitions.append(fb.Transition(
            _guid(12), marker, 24000, 24000, fb.Condition([]), (0, 0), 100, 2, None))
        inst = self.p.instruments[sound] = fb.Instrument(
            sound, "event", self.parent.guid, 0, 0, 0, 100, (0, 0), 0, fb.ZERO, 2, 0, 0,
            fb.Condition([]), {}, event=child.guid)
        self.timeline.placements.append(fb.Placement(sound, 0, 48000, True))
        parent, nested = fr.Builder(self.p).build()["events"]
        self.assertFalse(nested["oneshot"])
        self.assertFalse(parent["oneshot"])
        self.assertTrue(parent["descriptionOneshot"])
        inst.loop_count = -1
        self.assertNotIn("descriptionOneshot", self.export())
        inst.loop_count = 0
        self.timeline.placements[0].length = 0
        self.assertNotIn("descriptionOneshot", self.export())

        # A sheet has no timeline end. Inherit even a child's conditional
        # loop, which only appears in its public description.
        self.timeline.placements.clear()
        parameter, layout = _guid(13), _guid(14)
        self.p.parameters[parameter] = fb.Parameter(parameter, "Gate", 0, 0, 0, 1, 0, 0, [])
        self.p.layouts[layout] = fb.Layout(layout, parameter, [sound], [], 0)
        self.parent.layouts.append(layout)
        timeline.transitions[0].condition = fb.Condition([("stopping", True)])
        parent, nested = fr.Builder(self.p).build()["events"]
        self.assertTrue(parent["oneshot"])
        self.assertFalse(nested["descriptionOneshot"])
        self.assertFalse(parent["descriptionOneshot"])
