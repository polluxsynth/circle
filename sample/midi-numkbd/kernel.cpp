//
// kernel.cpp
//
// Circle - A C++ bare metal environment for Raspberry Pi
// Copyright (C) 2016  R. Stange <rsta2@o2online.de>
// 
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.
//
#include "kernel.h"
#include "rawkeys.h"
#include <circle/string.h>

static const char From[] = "kernel";

CKernel *CKernel::s_pThis = 0;
// The user-configurable settings (program/bank numbering, bank select CC,
// MIDI channel) are read from cmdline.txt: see settings.h. The ones that can
// be changed from the numpad are also stored in a raw SD card sector, which
// overrides cmdline.txt: see settingsstore.h.

// How many "umidiN" device names to try when looking for a MIDI device
static const unsigned MaxMIDIDevices = 4;

// LED patterns. Each starts with its dark phase, so a change of mode is
// visible at once.
//
// While a number is being typed: 4 Hz, 50% duty (125 ms off, then 125 ms on)
static const unsigned EntryBlinkPeriodMs = 250;

// In bank lock mode: 85% on / 15% off, once a second (150 ms off, 850 ms on)
static const unsigned BankLockPeriodMs = 1000;
static const unsigned BankLockOffMs = 150;

CKernel::CKernel(void): m_Settings(m_Options),
			m_Timer(&m_Interrupt),
			m_EMMC(&m_Interrupt, &m_Timer),
			m_Storage(&m_EMMC),
			//m_Serial(&m_Interrupt),
			m_USBHCI(&m_Interrupt, &m_Timer, TRUE),
			m_pKeyboard(0),
			m_pMIDI(0),
			m_Logger(m_Options.GetLogLevel(), &m_Timer),
			m_Reboot(false),
			m_KeyDecoder(),
			m_nLastDropped(0),
			m_nLastProgramDropped(0),
			m_Selector(m_Settings.FirstProgramNumber,
				   CProgramSelector::DefaultTimeoutMs,
				   0, m_Settings.FirstBankNumber),
			m_SettingsMode(),
			m_Blink(),
			m_bLEDOn(true),
			m_LEDMode(LEDSteady),
			m_nPatternStartMs(0)
{
	s_pThis = this;
}

CKernel::~CKernel(void)
{
}

boolean CKernel::Initialize(void)
{
	bool bOK = TRUE;
	
	if (bOK)
		bOK = m_Serial.Initialize(115200);
	if (bOK)
		bOK = m_Logger.Initialize(&m_Serial);
	if (bOK)
		bOK = m_Interrupt.Initialize();
	if (bOK)
		bOK = m_Timer.Initialize();
	if (bOK)
		bOK = m_USBHCI.Initialize();
	if (bOK)
		LoadStoredSettings();	// not fatal if the SD card is no good
	if (bOK)
		m_Settings.Report();	// after the stored settings have been applied

	m_ActLED.Blink(2);

	return bOK;
}

TShutdownMode CKernel::Run(void)
{
	LOGDBG("MIDI Numkbd starting up\n");
	m_ActLED.On();

	while (!m_Reboot) {
		boolean bUpdated = m_USBHCI.UpdatePlugAndPlay();

		if (bUpdated) {
			if (m_pKeyboard == 0)
				AttachKeyboard();
			if (m_pMIDI == 0)
				AttachMIDI();
		}

		// Drain key events queued by the USB callback. All the slow
		// work (logging, and later MIDI output) happens here.
		TKeyEvent Event;
		while (m_KeyQueue.Pop(Event))
			HandleKey(Event);

		// Program changes reported by the MIDI device
		TProgramEvent ProgramEvent;
		while (m_ProgramQueue.Pop(ProgramEvent))
			HandleProgramChange(ProgramEvent);

#ifdef MIDI_RX_DEBUG
		TMidiRxDebug RxDebug;
		while (m_RxDebugQueue.Pop(RxDebug))
			LOGNOTE("MIDI in: cable %u, %u byte(s): %02X %02X %02X",
				(unsigned) RxDebug.ucCable, (unsigned) RxDebug.ucLength,
				(unsigned) RxDebug.Data[0], (unsigned) RxDebug.Data[1],
				(unsigned) RxDebug.Data[2]);
#endif

		// Commit a half-typed number once the idle timeout expires, unless
		// in settings mode (then nothing is sent).
		if (!m_SettingsMode.Active())
			DoAction(m_Selector.Tick(NowMs()));

		// The settings mode times out by itself when left alone
		DoSettingsAction(m_SettingsMode.Tick(NowMs()));

		UpdateLED();

		unsigned nDropped = m_KeyQueue.Dropped();
		if (nDropped != m_nLastDropped) {
			LOGWARN("Key queue overflow, %u events dropped in total", nDropped);
			m_nLastDropped = nDropped;
		}

		unsigned nProgramDropped = m_ProgramQueue.Dropped();
		if (nProgramDropped != m_nLastProgramDropped) {
			LOGWARN("Program change queue overflow, %u events dropped in total", nProgramDropped);
			m_nLastProgramDropped = nProgramDropped;
		}

		m_Timer.MsDelay(1);
	}
	LOGDBG("Rebooting\n");
	return ShutdownReboot;
}

void CKernel::AttachKeyboard(void)
{
	LOGDBG("PnP updated, looking for keyboard");

	CUSBKeyboardDevice *pKeyboard = (CUSBKeyboardDevice *)
		m_DeviceNameService.GetDevice("ukbd1", FALSE);
	if (pKeyboard == 0)
		return;

	LOGDBG("Numpad connected");

	// Reset the report history before registering the callback, 
	// to avoid race with the callback.
	m_KeyDecoder.Reset();

	pKeyboard->RegisterRemovedHandler(DeviceRemovedHandler, this);
	pKeyboard->RegisterKeyStatusHandlerRaw(KeyStatusHandlerRaw, FALSE, this);
	pKeyboard->SetLEDs(LED_NUM_LOCK);
	m_bLEDOn = true;
	m_LEDMode = LEDSteady;

	m_pKeyboard = pKeyboard;
}

// Look for a USB MIDI device. Circle registers each one as "umidi1",
// "umidi2", ... (numbers are recycled), and we use the first one present.
// Besides sending, we listen for program changes from the device, so that
// +/- and the bank lock continue from the preset it has been changed to
// (see HandleProgramChange()). All other incoming MIDI data is read by the
// driver and ignored.
void CKernel::AttachMIDI(void)
{
	for (unsigned i = 1; i <= MaxMIDIDevices; i++) {
		CString Name;
		Name.Format("umidi%u", i);

		CUSBMIDIDevice *pMIDI = (CUSBMIDIDevice *)
			m_DeviceNameService.GetDevice(Name, FALSE);
		if (pMIDI == 0)
			continue;

		LOGNOTE("MIDI device %s connected", (const char *) Name);

		pMIDI->RegisterRemovedHandler(MIDIRemovedHandler, this);
		pMIDI->RegisterPacketHandler(MIDIPacketHandler, this);
		m_pMIDI = pMIDI;
		return;
	}
}

// Called from the USB plug-and-play code when the MIDI device goes away,
// i.e. from within UpdatePlugAndPlay() in Run(). That is the same context
// that sends MIDI, so SendProgramChange() cannot be using the pointer
// while it is cleared.
// (Verified in Circle 51.1.1 that the removal code isn't called
// from interupt context).
void CKernel::MIDIRemovedHandler(CDevice *pDevice, void *pContext)
{
	CKernel *pThis = static_cast<CKernel *>(pContext);

	assert(pThis != 0);
	pThis->m_pMIDI = 0;
	LOGNOTE("MIDI device removed");
}

void CKernel::DeviceRemovedHandler(CDevice *pDevice, void *pContext)
{
	CKernel *pThis = static_cast<CKernel *>(pContext);

	assert(pThis != 0);
	pThis->m_pKeyboard = 0;

	LOGDBG("Numpad removed");
}

// May be called in interrupt context. Only compare, enqueue and return.
// Raw mode reports the set of keys currently held, not press events;
// the decoder finds the new presses, and which of them were shifted by *
// (see keyreports.h).
void CKernel::KeyStatusHandlerRaw(unsigned char ucModifiers, const unsigned char RawKeys[6], void *pContext)
{
	CKernel *pThis = static_cast<CKernel *>(pContext);

	assert(pThis != 0);

	pThis->m_KeyDecoder.Process(RawKeys,
		[pThis, ucModifiers](unsigned char ucKey, bool bShift) {
			pThis->m_KeyQueue.Push(TKeyEvent{ucKey, ucModifiers, bShift});
		});
}

// May be called in interrupt context. Only parse, enqueue and return.
// The channel is not checked here (the setting is for the main loop to
// read, see HandleProgramChange()), and nothing is logged.
void CKernel::MIDIPacketHandler(unsigned nCable, u8 *pPacket, unsigned nLength,
				unsigned nDevice, void *pParam)
{
	CKernel *pThis = static_cast<CKernel *>(pParam);
	assert(pThis != 0);

#ifdef MIDI_RX_DEBUG
	if (nLength > 0 && pPacket[0] < 0xF8) {
		TMidiRxDebug Debug = {};
		Debug.ucCable = nCable;
		Debug.ucLength = nLength > 3 ? 3 : nLength;
		for (unsigned i = 0; i < Debug.ucLength; i++)
			Debug.Data[i] = pPacket[i];
		pThis->m_RxDebugQueue.Push(Debug);
	}
#endif

	CMidiInput::TProgramChange Change;
	if (!CMidiInput::ParseProgramChange(pPacket, nLength, Change))
		return;

	pThis->m_ProgramQueue.Push(TProgramEvent{Change.ucChannel, Change.ucProgram});
}

// Main-loop context: the device says it is now on this program. Only
// messages on the channel we send on count. Nothing is sent in reply: the
// selector just takes the new number as the one to continue from.
void CKernel::HandleProgramChange(const TProgramEvent &Event)
{
	if (Event.ucChannel != (m_Settings.MidiChannel & 0x0F)) {
		LOGNOTE("Program change %u on channel %u ignored (using channel %u)",
		       (unsigned) Event.ucProgram, (unsigned) Event.ucChannel + 1,
		       m_Settings.MidiChannelNumber());
		return;
	}

	m_Selector.ProgramReceived(Event.ucProgram);
	LOGNOTE("Program change received: channel %u program %u (shown as %d)",
		(unsigned) Event.ucChannel + 1, (unsigned) Event.ucProgram,
		(int) Event.ucProgram + m_Settings.FirstProgramNumber);
}

// Main-loop context: safe to log, block briefly, send MIDI, etc.
void CKernel::HandleKey(const TKeyEvent &Event)
{
	LOGDBG("Key down: Modifier 0x%02X Code 0x%02X",
		(unsigned) Event.ucModifiers, (unsigned) Event.ucKey);

	// In the settings mode the keys are the mode's, not the selector's.
	// (Holding * on while typing the value is fine: the shift flag is
	// only looked at below, when the mode is off.)
	if (m_SettingsMode.Active()) {
		m_Blink.Clear();	// any key cuts short a sequence still playing
		DoSettingsAction(m_SettingsMode.KeyPressed(Event.ucKey, NowMs()));
		return;
	}

	// * and a digit together: settings mode, for the setting with that
	// number. A number that is no setting is rejected (and the mode is
	// not started).
	if (Event.bShift && isNumeric(Event.ucKey)) {
		int nSetting = keyVal(Event.ucKey);

		// Whatever was half-typed is dropped, not sent later (see Run()).
		m_Selector.Abort();

		CSettingsMode::TAction Action = m_SettingsMode.Begin(nSetting, NowMs());
		if (Action.Type == CSettingsMode::TAction::ActNone)
			LOGNOTE("Settings mode on, setting %d", nSetting);
		m_Blink.Clear();
		DoSettingsAction(Action);
		return;
	}

	bool bBankLock = m_Selector.BankLock();
	bool bBankPending = m_Selector.BankSelectPending();

	CProgramSelector::TAction Action = m_Selector.KeyPressed(Event.ucKey, NowMs());
	DoAction(Action);
	if (Action.IsNone() && m_Selector.EntryDigits() > 0)
		LOGDBG("Entry so far: %d", m_Selector.EntryNumber());

	if (m_Selector.BankLock() != bBankLock)
		LOGNOTE("Bank lock %s", m_Selector.BankLock() ? "on" : "off");
	if (m_Selector.BankSelectPending() != bBankPending)
		LOGDBG("Bank select %s", m_Selector.BankSelectPending() ? "waiting for digit" : "cancelled");
}

void CKernel::DoAction(const CProgramSelector::TAction &Action)
{
	switch (Action.Type) {
	case CProgramSelector::TAction::ActProgram:
		SendProgramChange(Action.Value);
		break;

	case CProgramSelector::TAction::ActBank:
		SendBankSelect(Action.Value);
		break;

	default:
		break;
	}
}

// Send a channel message to the MIDI device, if there is one.
// Main loop only: the USB bulk transfer behind SendPlainMIDI() blocks
// (typically around a millisecond) so it must never be called from IRQ
// context.
void CKernel::SendMIDI(const u8 *pMessage, unsigned nLength)
{
	CUSBMIDIDevice *pMIDI = m_pMIDI;
	if (pMIDI == 0) {
		LOGWARN("No MIDI device connected, message not sent");
		return;
	}

	// Cable number 0; the driver wraps the message in a USB-MIDI event packet.
	if (!pMIDI->SendPlainMIDI(0, pMessage, nLength))
		LOGWARN("Sending MIDI message failed");
}

// MIDI Program Change: status 0xCn, one data byte.
void CKernel::SendProgramChange(unsigned nProgram)
{
	LOGNOTE("Program change: channel %u program %u",
		m_Settings.MidiChannel + 1, nProgram);

	assert(nProgram <= 127);
	const u8 Message[] = {
		(u8) (0xC0 | (m_Settings.MidiChannel & 0x0F)),
		(u8) (nProgram & 0x7F)
	};
	SendMIDI(Message, sizeof Message);
}

// MIDI Control Change used for bank select (32, Bank Select LSB, by default,
// which is what the Prophet Rev2 uses): status 0xBn, controller number, value.
void CKernel::SendBankSelect(unsigned nBank)
{
	LOGNOTE("Bank select: channel %u bank %d (CC %u value %u)",
		m_Settings.MidiChannel + 1, (int) nBank + m_Settings.FirstBankNumber,
		(unsigned) m_Settings.BankSelectCC, nBank);

	assert(nBank <= 127);
	const u8 Message[] = {
		(u8) (0xB0 | (m_Settings.MidiChannel & 0x0F)),
		m_Settings.BankSelectCC,
		(u8) (nBank & 0x7F)
	};
	SendMIDI(Message, sizeof Message);
}

// Millisecond count for the selector's timeout. GetTicks() runs at HZ
// ticks per second and takes over a year to wrap.
unsigned CKernel::NowMs(void)
{
	return m_Timer.GetTicks() * (1000 / HZ);
}

// Show the mode on the NumLock LED (see the TLEDMode comment in kernel.h).
// Runs in the main loop only, because SetLEDs() is a blocking USB control
// transfer; it is only called when the LED actually needs to change.
void CKernel::UpdateLED(void)
{
	CUSBKeyboardDevice *pKeyboard = m_pKeyboard;
	if (pKeyboard == 0)
		return;

	// Waiting for the user to finish something (digits of a number, or
	// the digit after /) takes precedence over the bank lock pattern.
	TLEDMode Mode = LEDSteady;
	if (   m_SettingsMode.Active()
	    || m_Selector.EntryDigits() > 0
	    || m_Selector.BankSelectPending())
		Mode = LEDEntry;
	else if (m_Selector.BankLock())
		Mode = LEDBankLock;

	unsigned nNowMs = NowMs();
	if (Mode != m_LEDMode) {
		m_LEDMode = Mode;
		m_nPatternStartMs = nNowMs;
	}

	// Where are we in the pattern? Computed from the start time rather
	// than by counting toggles, so timer granularity and loop jitter
	// can't accumulate into drift.
	unsigned nPhaseMs = nNowMs - m_nPatternStartMs;

	bool bOn = true;
	if (m_Blink.Active(nNowMs)) {
		// An acknowledgement is playing: it takes the
		// LED over from the mode pattern until it is done.
		bOn = m_Blink.IsOn(nNowMs);
	} else {
		switch (Mode) {
		case LEDEntry:
			bOn = nPhaseMs % EntryBlinkPeriodMs >= EntryBlinkPeriodMs / 2;
			break;

		case LEDBankLock:
			bOn = nPhaseMs % BankLockPeriodMs >= BankLockOffMs;
			break;

		default:
			break;
		}
	}

	if (bOn != m_bLEDOn) {
		pKeyboard->SetLEDs(bOn ? LED_NUM_LOCK : 0);
		m_bLEDOn = bOn;
	}
}

// Carries out what the settings mode decided, and gives the feedback
// (there is no display; the NumLock LED is all there is).
void CKernel::DoSettingsAction(const CSettingsMode::TAction &Action)
{
	switch (Action.Type) {
	case CSettingsMode::TAction::ActSet:
		if (ApplySetting(Action.Setting, Action.Value))
			m_Blink.BuildAccepted();
		else
			m_Blink.BuildRejected();
		m_Blink.Start(NowMs());
		break;

	case CSettingsMode::TAction::ActRejected:
		LOGNOTE("Settings: rejected");
		m_Blink.BuildRejected();
		m_Blink.Start(NowMs());
		break;

	case CSettingsMode::TAction::ActReboot:
		LOGNOTE("Settings: reboot requested");
		m_Reboot = true;
		break;

	case CSettingsMode::TAction::ActExit:
		LOGNOTE("Settings mode off");
		m_Blink.Clear();
		break;

	default:
		break;
	}
}

// Changes a setting while running; false if there is no such setting or
// the value is not valid for it.
bool CKernel::ApplySetting(int nSetting, int nValue)
{
	switch (nSetting) {
	case CSettingsMode::SettingMidiChannel:
		if (!m_Settings.SetMidiChannel(nValue))
			return false;
		LOGNOTE("MIDI channel is now %u", m_Settings.MidiChannelNumber());

		// The new channel is in force for this session either way. If it
		// can't be stored, say so with the "rejected" blink: it will not
		// survive a restart.
		return SaveSettings();

	default:
		return false;
	}
}

// Reads the stored settings from the SD card and applies them over what came
// from cmdline.txt. Anything wrong with the card or the stored data is
// logged and otherwise ignored: the device then runs on cmdline.txt and
// the defaults, which is what it did before settings were stored at all.
void CKernel::LoadStoredSettings(void)
{
	if (!m_EMMC.Initialize()) {
		LOGWARN("SD card not available: settings will not be stored");
		return;
	}

	if (!m_Storage.Initialize())
		return;		// has said why

	CSettingsStore::TSettings Stored;
	CSettingsStore::TResult Result = m_Storage.Load(Stored);
	if (Result == CSettingsStore::ResultBlank) {
		LOGNOTE("No stored settings");
		return;
	}
	if (Result != CSettingsStore::ResultOk) {
		LOGWARN("Stored settings ignored: %s", CSettingsStore::ResultName(Result));
		return;
	}

	if (Stored.MidiChannel != CSettingsStore::NotStored)
		m_Settings.ApplyStored(Stored.MidiChannel);
}

// Writes the settings that can be changed at run time to the SD card. Blocks
// for a few milliseconds; main loop only.
bool CKernel::SaveSettings(void)
{
	if (!m_Storage.Usable()) {
		LOGWARN("Settings not saved: no usable storage");
		return false;
	}

	CSettingsStore::TSettings Stored;
	Stored.MidiChannel = m_Settings.MidiChannelNumber();
	if (!m_Storage.Save(Stored)) {
		LOGWARN("Saving the settings failed");
		return false;
	}

	LOGNOTE("Settings saved");
	return true;
}
