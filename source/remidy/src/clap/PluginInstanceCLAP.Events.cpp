#include <algorithm>
#include <umppi/umppi.hpp>
#include "PluginFormatCLAP.hpp"
#include "../utils.hpp"

namespace remidy {
    void PluginInstanceCLAP::CLAPUmpInputDispatcher::onAC(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t bank, remidy::uint7_t index, uint32_t data, bool relative) {
        // not in CLAP_CORE_EVENT_SPACE_ID
    }
    void PluginInstanceCLAP::CLAPUmpInputDispatcher::onCC(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t index, uint32_t data) {
        addMidiChannelMessage(group, channel, 0xB, index & 0x7F, data, index & 0x7F, static_cast<uint8_t>(data >> 25));
    }
    void PluginInstanceCLAP::CLAPUmpInputDispatcher::onPNAC(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t note, uint8_t index, uint32_t data) {
        // not in CLAP_CORE_EVENT_SPACE_ID
    }
    void PluginInstanceCLAP::CLAPUmpInputDispatcher::onPNRC(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t note, uint8_t index, uint32_t data) {
        // not in CLAP_CORE_EVENT_SPACE_ID
    }
    void PluginInstanceCLAP::CLAPUmpInputDispatcher::addTuningExpression(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t note, double semitones) {
        auto evt = reinterpret_cast<clap_event_note_expression_t *>(owner->events_in->tryAllocate(alignof(void *),
                                                                                       sizeof(clap_event_note_expression_t)));
        if (!evt)
            return;
        evt->header.size = sizeof(clap_event_note_expression_t);
        evt->header.time = timestamp();
        evt->header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        evt->header.type = CLAP_EVENT_NOTE_EXPRESSION;
        evt->header.flags = 0;
        evt->note_id = -1;
        evt->port_index = group;
        evt->channel = channel;
        evt->expression_id = CLAP_NOTE_EXPRESSION_TUNING;
        evt->key = note;
        evt->value = std::clamp(semitones, -120.0, 120.0);
    }

    void PluginInstanceCLAP::CLAPUmpInputDispatcher::addMidiChannelMessage(remidy::uint4_t group, remidy::uint4_t channel, uint8_t statusNibble, uint8_t midi2Index, uint32_t midi2Data, uint8_t midi1Data1, uint8_t midi1Data2) {
        // CLAP has no typed event for channel messages; use a raw MIDI dialect the note port declares, else drop it.
        const auto dialects = group < owner->input_note_port_dialects.size()
            ? owner->input_note_port_dialects[group].load(std::memory_order_acquire) : 0u;
        const auto status = static_cast<uint8_t>(((statusNibble & 0xF) << 4) | (channel & 0xF));
        if (dialects & CLAP_NOTE_DIALECT_MIDI2) {
            clap_event_midi2_t evt{};
            evt.header.size = sizeof(clap_event_midi2_t);
            evt.header.time = timestamp();
            evt.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            evt.header.type = CLAP_EVENT_MIDI2;
            evt.header.flags = 0;
            evt.port_index = group;
            evt.data[0] = (0x4u << 28) | (static_cast<uint32_t>(group & 0xF) << 24) | (static_cast<uint32_t>(status) << 16) | (static_cast<uint32_t>(midi2Index) << 8);
            evt.data[1] = midi2Data;
            owner->events_in->tryPush(&evt.header);
        } else if (dialects & (CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE)) {
            clap_event_midi_t evt{};
            evt.header.size = sizeof(clap_event_midi_t);
            evt.header.time = timestamp();
            evt.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            evt.header.type = CLAP_EVENT_MIDI;
            evt.header.flags = 0;
            evt.port_index = group;
            evt.data[0] = status;
            evt.data[1] = midi1Data1 & 0x7F;
            evt.data[2] = midi1Data2 & 0x7F;
            owner->events_in->tryPush(&evt.header);
        }
    }

    void PluginInstanceCLAP::CLAPUmpInputDispatcher::onPitchBend(remidy::uint4_t group, remidy::uint4_t channel, int8_t perNoteOrMinus, uint32_t data) {
        if (perNoteOrMinus >= 0) {
            const auto key = static_cast<remidy::uint7_t>(perNoteOrMinus);
            addTuningExpression(group, channel, key,
                                note_tuning_offsets[(channel & 0xF) * 128 + (key & 0x7F)] + perNotePitchBendSemitones(data));
        } else
            addMidiChannelMessage(group, channel, 0xE, 0, data, static_cast<uint8_t>((data >> 18) & 0x7F), static_cast<uint8_t>(data >> 25));
    }

    void PluginInstanceCLAP::CLAPUmpInputDispatcher::onPressure(remidy::uint4_t group, remidy::uint4_t channel, int8_t perNoteOrMinus, uint32_t data) {
        // FIXME: implement using CLAP_NOTE_EXPRESSION_PRESSURE for PAf.
        if (perNoteOrMinus < 0)
            addMidiChannelMessage(group, channel, 0xD, 0, data, static_cast<uint8_t>(data >> 25), 0);
    }
    void PluginInstanceCLAP::CLAPUmpInputDispatcher::onProgramChange(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t flags, remidy::uint7_t program, remidy::uint7_t bankMSB, remidy::uint7_t bankLSB) {
        // not in CLAP_CORE_EVENT_SPACE_ID
    }
    void PluginInstanceCLAP::CLAPUmpInputDispatcher::onRC(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t bank, remidy::uint7_t index, uint32_t data, bool relative) {
        // not in CLAP_CORE_EVENT_SPACE_ID
    }
    void PluginInstanceCLAP::CLAPUmpInputDispatcher::onNoteOn(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t note, uint8_t attributeType, uint16_t velocity, uint16_t attribute) {
        auto evt = reinterpret_cast<clap_event_note_t *>(owner->events_in->tryAllocate(alignof(void *),
                                                                                       sizeof(clap_event_note_t)));
        if (!evt)
            return;
        evt->header.size = sizeof(clap_event_note_t);
        evt->header.time = timestamp();
        evt->header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        evt->header.type = CLAP_EVENT_NOTE_ON;
        evt->header.flags = 0;
        evt->note_id = -1;
        evt->port_index = group;
        evt->channel = channel;
        evt->key = note;
        evt->velocity = (double) velocity / UINT16_MAX;

        auto& offset = note_tuning_offsets[(channel & 0xF) * 128 + (note & 0x7F)];
        offset = attributeType == umppi::MidiNoteAttributeType::Pitch7_9 ? pitch7_9OffsetSemitones(note, attribute) : 0.0;
        if (offset != 0.0)
            addTuningExpression(group, channel, note, offset);
    }
    void PluginInstanceCLAP::CLAPUmpInputDispatcher::onNoteOff(remidy::uint4_t group, remidy::uint4_t channel, remidy::uint7_t note, uint8_t attributeType, uint16_t velocity, uint16_t attribute) {
        auto evt = reinterpret_cast<clap_event_note_t *>(owner->events_in->tryAllocate(alignof(void *),
                                                                                       sizeof(clap_event_note_t)));
        if (!evt)
            return;
        evt->header.size = sizeof(clap_event_note_t);
        evt->header.time = timestamp();
        evt->header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        evt->header.type = CLAP_EVENT_NOTE_OFF;
        evt->header.flags = 0;
        evt->note_id = -1;
        evt->port_index = group;
        evt->channel = channel;
        evt->key = note;
        evt->velocity = (double) velocity / UINT16_MAX;
    }

    void PluginInstanceCLAP::CLAPUmpInputDispatcher::onSysEx7(remidy::uint4_t group, const uint8_t* data, size_t size) {
        // tryPush() copies the bytes into the event list heap, which lives until the list is cleared after process().
        clap_event_midi_sysex_t evt{};
        evt.header.size = sizeof(clap_event_midi_sysex_t);
        evt.header.time = timestamp();
        evt.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        evt.header.type = CLAP_EVENT_MIDI_SYSEX;
        evt.header.flags = 0;
        evt.port_index = group;
        evt.buffer = data;
        evt.size = static_cast<uint32_t>(size);
        owner->events_in->tryPush(&evt.header);
    }

}
