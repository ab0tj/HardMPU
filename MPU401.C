/*
 *  Copyright (C) 2002-2012  The DOSBox Team
 *  Copyright (C) 2013-2014  bjt, elianda
 *  Copyright (C) 2015		 ab0tj
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
 */

/*
 * --------------------------------------------
 * HardMPU by ab0tj - Hardware MPU-401 Emulator
 * --------------------------------------------
 * 
 * Based on mpu401.c from SoftMPU by bjt which was
 * based on original mpu401.c from DOSBox
 *
 */

/* SOFTMPU: Moved exported functions & types to header */
#include "export.h"

/* HardMPU includes */
#include <avr/sfr_defs.h>
#include <avr/io.h>
#include <avr/interrupt.h>

/* SOFTMPU: Additional defines, typedefs etc. for C */
typedef unsigned short Bit16u;
typedef int Bits;
typedef signed char Bit8s;

/*typedef void (*PIC_EventHandler)(Bitu val);*/ /* SOFTMPU */

/* SOFTMPU: Stubbed functions */
void PIC_Init(void); /* SOFTMPU */
void PIC_AddEvent(EventID event,Bitu delay);
void PIC_RemoveEvents(EventID event);
bool PIC_EventPending(EventID event); /* HardMPU */

void MIDI_Init(bool delaysysex,bool fakeallnotesoff);
void MIDI_RawOutByte(Bit8u data);
bool MIDI_Available(void);

void MPU401_Event(void);
void MPU401_ResetDone(void); /* SOFTMPU */
void MPU401_EOIHandler(void);
static void MPU401_Reset(void);
static void MPU401_EOIHandlerDispatch(void);
static void ClockUpdate(void); /* HardMPU: recording */
static bool ClockNeeded(void);
static void ClockSchedule(void);
static void RecClock(void);
static void RecStandby(void);
static void RecStart(void);

#define MPU401_VERSION  0x15
#define MPU401_REVISION 0x01
#define MPU401_QUEUE 512 /* HardMPU: Was 32. A real MPU-PC98 keeps over 300 bytes of MIDI IN while the host does not read */
#define MPU401_TIMECONSTANT 60000 /* HardMPU: exact with a 4 kHz timer (SoftMPU used 58000) */
#define MPU401_RESETBUSY 27*(RTCFREQ/1000) /* SOFTMPU */

enum MpuMode { M_UART,M_INTELLIGENT };
typedef enum MpuMode MpuMode; /* SOFTMPU */
enum MpuDataType {T_OVERFLOW,T_MARK,T_MIDI_SYS,T_MIDI_NORM,T_COMMAND};
typedef enum MpuDataType MpuDataType; /* SOFTMPU */
enum MpuRecState {R_OFF,R_STANDBY,R_ON}; /* HardMPU */
typedef enum MpuRecState MpuRecState;

/* Messages sent to MPU-401 from host */
#define MSG_EOX					0xf7
#define MSG_OVERFLOW			0xf8
#define MSG_MARK				0xfc

/* Messages sent to host from MPU-401 */
#define MSG_MPU_OVERFLOW		0xf8
#define MSG_MPU_COMMAND_REQ		0xf9
#define MSG_MPU_END				0xfc
#define MSG_MPU_CLOCK			0xfd
#define MSG_MPU_ACK				0xfe
#define MSG_MPU_SYSTEM			0xff	/* HardMPU: MIDI system message follows */
#define MSG_MPU_MEASURE_END		0xf9	/* HardMPU: MPU MARK, after a timing byte */
#define REC_OVERFLOW			240		/* HardMPU: record counter limit */

/* HardMPU: MPU config bits */
#define CONFIG_SYSEXDELAY		(mpu.config & 0x80)
#define CONFIG_FAKEALLNOTESOFF	(mpu.config & 0x40)
#define CONFIG_VERSIONFIX		(mpu.config & 0x20)
#define CONFIG_MIDIPORT			(mpu.config & 0x10)

static struct {
	bool intelligent;
        Bit8u config;
        MpuMode mode;
	Bit8u queue[MPU401_QUEUE];
	Bit16u queue_pos,queue_used;	/* HardMPU: 16 bits for the larger queue */
	struct track {
		Bits counter;
		Bit8u value[8],sys_val;
		Bit8u vlength,length;
		MpuDataType type;
	} playbuf[8],condbuf;
	struct {
		bool conductor,cond_req,cond_set, block_ack;
		bool playing,reset;
		bool wsd,wsm,wsd_start;
		bool run_irq,irq_pending;
		bool send_now;
		bool eoi_scheduled;
		Bit8s data_onoff;
		Bitu command_byte,cmd_pending;
		Bit8u tmask,cmask,amask;
		Bit16u midi_mask;
		Bit16u req_mask;
		Bit8u channel,old_chan;
	} state;
	struct {
		Bit8u timebase,old_timebase;
		Bitu frac;	/* HardMPU: carried remainder of the clock period */
		Bit8u tempo,old_tempo;
		Bit8u tempo_rel,old_tempo_rel;
		Bit8u tempo_grad;
		Bit8u cth_rate,cth_counter;
		bool clock_to_host,cth_active;
		Bit8u midi_metro,metro_meas;	/* HardMPU: $E4, $E6 */
		bool no_rt;				/* HardMPU: $32 NO REAL TIME */
		Bit8u mclk_counter;		/* HardMPU: internal clocks since the last F8h */
	} clock;
	/* HardMPU: MIDI IN and recording (MPU-401 Technical Reference
	   Manual 1.5A, sections 3 to 6) */
	Bit8u queue_raw[MPU401_QUEUE/8];	/* 1 = MIDI IN data, not an MPU message */
	struct {
		MpuRecState state;
		Bit8u counter;			/* record counter, internal clocks */
		Bit16u meas_counter;	/* internal clocks since the last measure end */
		bool midi_started;		/* MIDI timing condition started (for $20) */
		/* switches */
		bool thru;				/* $88/$89 MIDI THRU */
		bool all_thru_off;		/* $33 */
		bool ano_off;			/* $30 ALL NOTES OFF : OFF */
		bool with_timing;		/* $34 */
		bool mode_mess;			/* $35 */
		bool excl_thru;			/* $37, $97 cancels it */
		bool common_to_host;	/* $38 */
		bool rt_to_host;		/* $39 */
		bool bender;			/* $86/$87 */
		bool data_in_stop;		/* $8A/$8B */
		bool measure_end;		/* $8C/$8D */
		bool rt_affection;		/* $90/$91 */
		bool excl_to_host;		/* $96/$97 */
		Bit8u prog[16];			/* PROGRAM CHANGE TABLE, 0xff = none */
		Bit8u host_status;		/* running status of data sent to the host, 0 = none */
		Bit8u notes[16][16];	/* MIDI IN TABLE: one bit per channel and key */
	} rec;
	struct {					/* MIDI IN message being assembled */
		Bit8u status;			/* running status, 0 = none */
		Bit8u buf[3];
		Bit8u len,pos;
		bool sysex;				/* inside F0 ... F7 */
	} in;
} mpu;

/* HardMPU: The timer interrupt also adds to the queue (record clock, FD),
   and the 16-bit counters are not read or written in one go, so the queue
   is used with interrupts off. */
Bitu QueueUsed() {
	Bitu n;
	Bit8u sreg=SREG;
	cli();
	n=mpu.queue_used;
	SREG=sreg;
	return n;
}

/* HardMPU: raw = MIDI IN data (record data, UART mode data). It does not
   hold up the play counters like an MPU request does, and MPU401_ReadData
   passes it to the host without acting on it. */
static void QueuePut(Bit8u data, bool raw) {
	Bit16u pos;
	Bit8u sreg=SREG;
	cli();
	if (mpu.queue_used<MPU401_QUEUE) {
		if (mpu.queue_pos>=MPU401_QUEUE) mpu.queue_pos-=MPU401_QUEUE;
		pos=mpu.queue_used+mpu.queue_pos;
		if (pos>=MPU401_QUEUE) pos-=MPU401_QUEUE;
		mpu.queue_used++;
		mpu.queue[pos]=data;
		if (raw) mpu.queue_raw[pos>>3]|=(1<<(pos&7));
		else mpu.queue_raw[pos>>3]&=~(1<<(pos&7));
	} /*else LOG(LOG_MISC,LOG_NORMAL)("MPU401:Data queue full");*/ /* SOFTMPU */
	SREG=sreg;
}

static void QueueByte(Bit8u data) {
	if (mpu.state.block_ack) {mpu.state.block_ack=false;return;}
	if (QueueUsed()==0 && mpu.intelligent) mpu.state.irq_pending=true;
	QueuePut(data,false);
}

static void QueueRaw(Bit8u data) {
	QueuePut(data,true);
}

static void ClrQueue(void) {
	Bit8u sreg=SREG;
	cli();
	mpu.queue_used=0;
	mpu.queue_pos=0;
	SREG=sreg;
}

void MPU401_WriteCommand(Bit8u val) { /* SOFTMPU */
	Bit8u i; /* SOFTMPU */
	if (mpu.state.reset) {
		if (mpu.state.cmd_pending || (val!=0x3f && val!=0xff)) {
			mpu.state.cmd_pending=val+1;
			return;
		}
		PIC_RemoveEvents(RESET_DONE);
		mpu.state.reset=false;
	}
	if (val<=0x2f) {
		switch (val&3) { /* MIDI stop, start, continue */
			case 1: {	/* HardMPU: FC only after a start, as a real MPU-PC98 */
				if (!mpu.clock.no_rt && mpu.rec.midi_started) MIDI_RawOutByte(0xfc);
				mpu.rec.midi_started=false;break;}
			case 2: {if (!mpu.clock.no_rt) MIDI_RawOutByte(0xfa);mpu.rec.midi_started=true;
				mpu.rec.meas_counter=0;mpu.clock.mclk_counter=0;break;}
			case 3: {if (!mpu.clock.no_rt) MIDI_RawOutByte(0xfb);mpu.rec.midi_started=true;break;}
		}
		switch (val&0xc) {
			case  0x4:      /* Stop */
				mpu.state.playing=false;
				if (!mpu.rec.ano_off)	/* HardMPU: $30 */
				for (i=0xb0;i<=0xbf;i++) {  /* All notes off (HardMPU: channel 16 too) */
					MIDI_RawOutByte(i);
					MIDI_RawOutByte(0x7b);
					MIDI_RawOutByte(0);
				}
				break;
			case 0x8:       /* Play */
				/*LOG(LOG_MISC,LOG_NORMAL)("MPU-401:Intelligent mode playback started");*/ /* SOFTMPU */
				mpu.state.playing=true;
				PIC_RemoveEvents(MPU_EVENT);
				ClrQueue();
				break;
		}
		/* HardMPU: MIDI START/CONTINUE or play start begins recording that
		   is on stand-by ($20, then $02), as a real MPU-PC98 does */
		if (mpu.rec.state==R_STANDBY && (mpu.rec.midi_started || mpu.state.playing))
			RecStart();
		/* HardMPU: Record stop, start / stand-by (section 5.1) */
		switch (val&0x30) {
			case 0x10:      /* Stop recording */
				if (mpu.rec.state==R_ON) {
					/* ACK first, then the final timing byte and DATA END */
					QueueByte(MSG_MPU_ACK);
					QueueRaw(mpu.rec.counter);
					QueueRaw(MSG_MPU_END);
					mpu.rec.host_status=0;
					mpu.rec.state=R_OFF;
					mpu.rec.counter=0;
					ClockUpdate();
					return;
				}
				if (mpu.rec.state==R_STANDBY) {
					/* a real MPU-PC98 also ends a stand-by with the
					   timing byte and DATA END */
					QueueByte(MSG_MPU_ACK);
					QueueRaw(mpu.rec.counter);
					QueueRaw(MSG_MPU_END);
					mpu.rec.host_status=0;
					mpu.rec.state=R_OFF;
					mpu.rec.counter=0;
					ClockUpdate();
					return;
				}
				mpu.rec.state=R_OFF;
				mpu.rec.counter=0;
				break;
			case 0x20:      /* Start recording or stand-by */
				/* ACK first, then the stored PROGRAM CHANGEs (as a real
				   MPU-PC98 does) */
				QueueByte(MSG_MPU_ACK);
				RecStandby();
				if (mpu.rec.midi_started || mpu.state.playing) RecStart();
				ClockUpdate();
				return;
		}
		ClockUpdate();
	}
	else if (val>=0xa0 && val<=0xa7) {      /* Request play counter */
		if (mpu.state.cmask&(1<<(val&7))) QueueByte((Bit8u)mpu.playbuf[val&7].counter);
	}
	else if (val>=0xd0 && val<=0xd7) {      /* Send data */
		mpu.state.old_chan=mpu.state.channel;
		mpu.state.channel=val&7;
		mpu.state.wsd=true;
		mpu.state.wsm=false;
		mpu.state.wsd_start=true;
	}
	else
	switch (val) {
		case 0xdf:      /* Send system message */
			mpu.state.wsd=false;
			mpu.state.wsm=true;
			mpu.state.wsd_start=true;
			break;
		case 0x8e:      /* Conductor */
			mpu.state.cond_set=false;
			break;
		case 0x8f:
			mpu.state.cond_set=true;
			break;
		case 0x94: /* Clock to host */
			mpu.clock.clock_to_host=false;
			break;
		case 0x95:
			mpu.clock.clock_to_host=true;
			break;
		/* HardMPU: MIDI IN switches (sections 5.2, 5.5) */
		case 0x32:      /* HardMPU: NO REAL TIME, stops F8h on MIDI OUT */
			mpu.clock.no_rt=true;
			ClockUpdate();
			break;
		case 0x30: mpu.rec.ano_off=true; break;
		case 0x33: mpu.rec.all_thru_off=true; break;
		case 0x34: mpu.rec.with_timing=true; break;
		case 0x35: mpu.rec.mode_mess=true; break;
		case 0x37: mpu.rec.excl_thru=true; break;
		case 0x38: mpu.rec.common_to_host=true; break;
		case 0x39: mpu.rec.rt_to_host=true; break;
		case 0x86: mpu.rec.bender=false; break;
		case 0x87: mpu.rec.bender=true; break;
		case 0x88: mpu.rec.thru=false; break;
		case 0x89: mpu.rec.thru=true; break;
		case 0x8a: mpu.rec.data_in_stop=false; mpu.rec.host_status=0; break;
		case 0x8b: mpu.rec.data_in_stop=true; mpu.rec.host_status=0; break;
		case 0x8c: mpu.rec.measure_end=false; break;
		case 0x8d: mpu.rec.measure_end=true; break;
		case 0x90: mpu.rec.rt_affection=false; break;
		case 0x91: mpu.rec.rt_affection=true; break;
		case 0x96: mpu.rec.excl_to_host=false; break;
		case 0x97: mpu.rec.excl_to_host=true; mpu.rec.excl_thru=false; break;
		case 0xba:      /* Clear record counter */
			mpu.rec.counter=0;
			break;
		case 0xc2: /* Internal timebase */
                        mpu.clock.timebase=48/(RTCFREQ/1000); /* SOFTMPU */
			break;
		case 0xc3:
                        mpu.clock.timebase=72/(RTCFREQ/1000); /* SOFTMPU */
			break;
		case 0xc4:
                        mpu.clock.timebase=96/(RTCFREQ/1000); /* SOFTMPU */
			break;
		case 0xc5:
                        mpu.clock.timebase=120/(RTCFREQ/1000); /* SOFTMPU */
			break;
		case 0xc6:
                        mpu.clock.timebase=144/(RTCFREQ/1000); /* SOFTMPU */
			break;
		case 0xc7:
                        mpu.clock.timebase=168/(RTCFREQ/1000); /* SOFTMPU */
			break;
		case 0xc8:
                        mpu.clock.timebase=192/(RTCFREQ/1000); /* SOFTMPU */
			break;
		/* Commands with data byte */
		case 0xe0: case 0xe1: case 0xe2: case 0xe4: case 0xe6: 
		case 0xe7: case 0xec: case 0xed: case 0xee: case 0xef:
			mpu.state.command_byte=val;
			break;
		/* Commands 0xa# returning data */
		case 0xab:      /* Request and clear recording counter */
			QueueByte(MSG_MPU_ACK);
			QueueRaw(mpu.rec.counter);	/* HardMPU: was always 0 */
			mpu.rec.counter=0;
			return;
		case 0xac:      /* Request version */
                        if (CONFIG_VERSIONFIX)
                        {
                                /* SOFTMPU: Fix missing music in Gateway by reversing version and ACK */
                                QueueByte(MPU401_VERSION);
                                QueueByte(MSG_MPU_ACK);
                        }
                        else
                        {
                                QueueByte(MSG_MPU_ACK);
                                QueueByte(MPU401_VERSION);
                        }
			return;
		case 0xad:      /* Request revision */
			QueueByte(MSG_MPU_ACK);
			QueueByte(MPU401_REVISION);
			return;
		case 0xae:		/* HardMPU: Request config */
			QueueByte(MSG_MPU_ACK);
			QueueByte(mpu.config);
			return;
		case 0xaf:      /* Request tempo */
			QueueByte(MSG_MPU_ACK);
			QueueByte(mpu.clock.tempo);
			return;
		case 0xb1:      /* Reset relative tempo */
			mpu.clock.tempo_rel=40;
			break;
		case 0xb9:      /* Clear play map */
			for (i=0;i<16;i++) mpu.rec.prog[i]=0xff;	/* HardMPU: and PROGRAM CHANGE TABLE */
			/* fall through */
		case 0xb8:      /* Clear play counters */
			if (!mpu.rec.ano_off)	/* HardMPU: $30 */
			for (i=0xb0;i<=0xbf;i++) {  /* All notes off (HardMPU: channel 16 too) */
				MIDI_RawOutByte((Bit8u)i);
				MIDI_RawOutByte(0x7b);
				MIDI_RawOutByte(0);
			}
			for (i=0;i<8;i++) {
				mpu.playbuf[i].counter=0;
				mpu.playbuf[i].type=T_OVERFLOW;
			}
			mpu.condbuf.counter=0;
			mpu.condbuf.type=T_OVERFLOW;
			if (!(mpu.state.conductor=mpu.state.cond_set)) mpu.state.cond_req=0;
			mpu.state.amask=mpu.state.tmask;
			mpu.state.req_mask=0;
			mpu.state.irq_pending=true;
			break;
		case 0xfe:		/* HardMPU: Reset with config byte */
			mpu.state.command_byte=val;
			break;
		case 0xff:      /* Reset MPU-401 */
			/*LOG(LOG_MISC,LOG_NORMAL)("MPU-401:Reset %X",val);*/ /* SOFTMPU */
            MIDI_RawOutByte(0xfc);	/* HardMPU: a real MPU-PC98 sends MIDI STOP, also after $32 */
            PIC_AddEvent(RESET_DONE,MPU401_RESETBUSY);
			mpu.state.reset=true;
			MPU401_Reset();
			if (mpu.mode==M_UART) return;//do not send ack in UART mode
			break;
		case 0x3f:      /* UART mode */
			/*LOG(LOG_MISC,LOG_NORMAL)("MPU-401:Set UART mode %X",val);*/ /* SOFTMPU */
			mpu.mode=M_UART;
			break;
		default:
			/*LOG(LOG_MISC,LOG_NORMAL)("MPU-401:Unhandled command %X",val);*/
			break;
	}
	QueueByte(MSG_MPU_ACK);
}

Bit8u MPU401_ReadData(void) { /* SOFTMPU */
	Bit8u ret=MSG_MPU_ACK;	// HardMPU: we shouldn't be running this function if the queue is empty.
	bool raw;
	Bit8u sreg=SREG;	/* HardMPU: see QueueUsed */
	cli();
	//if (mpu.queue_used) {
		if (mpu.queue_pos>=MPU401_QUEUE) mpu.queue_pos-=MPU401_QUEUE;
		ret=mpu.queue[mpu.queue_pos];
		raw=(mpu.queue_raw[mpu.queue_pos>>3]&(1<<(mpu.queue_pos&7)))!=0;
		mpu.queue_pos++;mpu.queue_used--;
	//}
	SREG=sreg;
	/* HardMPU: MIDI IN data (UART mode data, record data such as F0h, F7h,
	   F8h, F9h, FCh) is not an MPU message, so don't act on it. */
	if (!mpu.intelligent || mpu.mode==M_UART || raw) return ret;

	if (ret>=0xf0 && ret<=0xf7) { /* MIDI data request */
		mpu.state.channel=ret&7;
		mpu.state.data_onoff=0;
		mpu.state.cond_req=false;
	}
	if (ret==MSG_MPU_COMMAND_REQ) {
		mpu.state.data_onoff=0;
		mpu.state.cond_req=true;
		if (mpu.condbuf.type!=T_OVERFLOW) {
			mpu.state.block_ack=true;
			MPU401_WriteCommand(mpu.condbuf.value[0]);
			if (mpu.state.command_byte) MPU401_WriteData(mpu.condbuf.value[1]);
		}
	mpu.condbuf.type=T_OVERFLOW;
	}
	if (ret==MSG_MPU_END || ret==MSG_MPU_CLOCK || ret==MSG_MPU_ACK) {
		mpu.state.data_onoff=-1;
		MPU401_EOIHandlerDispatch();
	}
	return ret;
}

void MPU401_WriteData(Bit8u val) { /* SOFTMPU */
	static Bit8u length,cnt,posd; /* SOFTMPU */
	if (mpu.mode==M_UART) { MIDI_RawOutByte(val); return; }
	switch (mpu.state.command_byte) {       /* 0xe# command data */
		case 0x00:
			break;
		case 0xe0:      /* Set tempo */
			mpu.state.command_byte=0;
			mpu.clock.tempo=val;
			return;
		case 0xe1:      /* Set relative tempo */
			mpu.state.command_byte=0;
			/*if (val!=0x40) //default value
				LOG(LOG_MISC,LOG_ERROR)("MPU-401:Relative tempo change not implemented");*/ /* SOFTMPU */
			return;
		case 0xe7:      /* Set internal clock to host interval */
			mpu.state.command_byte=0;
			mpu.clock.cth_rate=val>>2;
			return;
		case 0xe4:      /* HardMPU: MIDI clocks per metronome beep */
			mpu.state.command_byte=0;
			mpu.clock.midi_metro=val;
			return;
		case 0xe6:      /* HardMPU: Metronome beeps per measure */
			mpu.state.command_byte=0;
			mpu.clock.metro_meas=val;
			return;
		case 0xec:      /* Set active track mask */
			mpu.state.command_byte=0;
			mpu.state.tmask=val;
			return;
		case 0xed: /* Set play counter mask */
			mpu.state.command_byte=0;
			mpu.state.cmask=val;
			return;
		case 0xee: /* Set 1-8 MIDI channel mask */
			mpu.state.command_byte=0;
			mpu.state.midi_mask&=0xff00;
			mpu.state.midi_mask|=val;
			return;
		case 0xef: /* Set 9-16 MIDI channel mask */
			mpu.state.command_byte=0;
			mpu.state.midi_mask&=0x00ff;
			mpu.state.midi_mask|=((Bit16u)val)<<8;
			return;
		//case 0xe2:    /* Set graduation for relative tempo */
		//case 0xe4:    /* Set metronome */
		//case 0xe6:    /* Set metronome measure length */
		case 0xfe: /* Config byte */
			mpu.state.command_byte=0;
			mpu.config=val;
			MPU401_Init();
			QueueByte(MSG_MPU_ACK);
			return;
		default:
			mpu.state.command_byte=0;
			return;
	}
	if (mpu.state.wsd) {    /* Directly send MIDI message */
		if (mpu.state.wsd_start) {
			mpu.state.wsd_start=0;
			cnt=0;
				switch (val&0xf0) {
					case 0xc0:case 0xd0:
						mpu.playbuf[mpu.state.channel].value[0]=val;
						length=2;
						break;
					case 0x80:case 0x90:case 0xa0:case 0xb0:case 0xe0:
						mpu.playbuf[mpu.state.channel].value[0]=val;
						length=3;
						break;
					case 0xf0:
						/*LOG(LOG_MISC,LOG_ERROR)("MPU-401:Illegal WSD byte");*/ /* SOFTMPU */
						mpu.state.wsd=0;
						mpu.state.channel=mpu.state.old_chan;
						return;
					default: /* MIDI with running status */
						cnt++;
						MIDI_RawOutByte(mpu.playbuf[mpu.state.channel].value[0]);
				}
		}
		if (cnt<length) {MIDI_RawOutByte(val);cnt++;}
		if (cnt==length) {
			mpu.state.wsd=0;
			mpu.state.channel=mpu.state.old_chan;
		}
		return;
	}
	if (mpu.state.wsm) {    /* Directly send system message */
		if (val==MSG_EOX) {MIDI_RawOutByte(MSG_EOX);mpu.state.wsm=0;return;}
		if (mpu.state.wsd_start) {
			mpu.state.wsd_start=0;
			cnt=0;
			switch (val) {
				case 0xf2:{ length=3; break;}
				case 0xf3:{ length=2; break;}
				case 0xf6:{ length=1; break;}
				case 0xf0:{ length=0; break;}
				default:
					length=0;
			}
		}
		if (!length || cnt<length) {MIDI_RawOutByte(val);cnt++;}
		if (cnt==length) mpu.state.wsm=0;
		return;
	}
	if (mpu.state.cond_req) { /* Command */
		switch (mpu.state.data_onoff) {
			case -1:
				return;
			case  0: /* Timing byte */
				mpu.condbuf.vlength=0;
				if (val<0xf0) mpu.state.data_onoff++;
				else {
					mpu.state.data_onoff=-1;
					MPU401_EOIHandlerDispatch();
					return;
				}
				if (val==0) mpu.state.send_now=true;
				else mpu.state.send_now=false;
				mpu.condbuf.counter=val;
				break;
			case  1: /* Command byte #1 */
				mpu.condbuf.type=T_COMMAND;
				if (val==0xf8 || val==0xf9) mpu.condbuf.type=T_OVERFLOW;
				mpu.condbuf.value[mpu.condbuf.vlength]=val;
				mpu.condbuf.vlength++;
				if ((val&0xf0)!=0xe0) MPU401_EOIHandlerDispatch();
				else mpu.state.data_onoff++;
				break;
			case  2:/* Command byte #2 */
				mpu.condbuf.value[mpu.condbuf.vlength]=val;
				mpu.condbuf.vlength++;
				MPU401_EOIHandlerDispatch();
				break;
		}
		return;
	}
	switch (mpu.state.data_onoff) { /* Data */
		case   -1:
			return;
		case    0: /* Timing byte */
			if (val<0xf0) mpu.state.data_onoff=1;
			else {
				mpu.state.data_onoff=-1;
				MPU401_EOIHandlerDispatch();
				return;
			}
			if (val==0) mpu.state.send_now=true;
			else mpu.state.send_now=false;
			mpu.playbuf[mpu.state.channel].counter=val;
			break;
		case    1: /* MIDI */
			mpu.playbuf[mpu.state.channel].vlength++;
			posd=mpu.playbuf[mpu.state.channel].vlength;
			if (posd==1) {
				switch (val&0xf0) {
					case 0xf0: /* System message or mark */
						if (val>0xf7) {
							mpu.playbuf[mpu.state.channel].type=T_MARK;
							mpu.playbuf[mpu.state.channel].sys_val=val;
							length=1;
						} else {
							/*LOG(LOG_MISC,LOG_ERROR)("MPU-401:Illegal message");*/ /* SOFTMPU */
							mpu.playbuf[mpu.state.channel].type=T_MIDI_SYS;
							mpu.playbuf[mpu.state.channel].sys_val=val;
							length=1;
						}
						break;
					case 0xc0: case 0xd0: /* MIDI Message */
						mpu.playbuf[mpu.state.channel].type=T_MIDI_NORM;
						length=mpu.playbuf[mpu.state.channel].length=2;
						break;
					case 0x80: case 0x90: case 0xa0:  case 0xb0: case 0xe0: 
						mpu.playbuf[mpu.state.channel].type=T_MIDI_NORM;
						length=mpu.playbuf[mpu.state.channel].length=3;
						break;
					default: /* MIDI data with running status */
						posd++;
						mpu.playbuf[mpu.state.channel].vlength++;
						mpu.playbuf[mpu.state.channel].type=T_MIDI_NORM;
						length=mpu.playbuf[mpu.state.channel].length;
						break;
				}
			}
			if (!(posd==1 && val>=0xf0)) mpu.playbuf[mpu.state.channel].value[posd-1]=val;
			if (posd==length) MPU401_EOIHandlerDispatch();
	}
}

static void MPU401_IntelligentOut(Bit8u chan) {
	Bit8u val, i; /* SOFTMPU */
	switch (mpu.playbuf[chan].type) {
		case T_OVERFLOW:
			break;
		case T_MARK:
			val=mpu.playbuf[chan].sys_val;
			if (val==0xfc) {
				MIDI_RawOutByte(val);
				mpu.state.amask&=~(1<<chan);
				mpu.state.req_mask&=~(1<<chan);
			}
			break;
		case T_MIDI_NORM:
			for (i=0;i<mpu.playbuf[chan].vlength;i++)
				MIDI_RawOutByte(mpu.playbuf[chan].value[i]);
			break;
		default:
			break;
	}
}

static void UpdateTrack(Bit8u chan) {
	MPU401_IntelligentOut(chan);
	if (mpu.state.amask&(1<<chan)) {
		mpu.playbuf[chan].vlength=0;
		mpu.playbuf[chan].type=T_OVERFLOW;
		mpu.playbuf[chan].counter=0xf0;
		mpu.state.req_mask|=(1<<chan);
	} else {
		if (mpu.state.amask==0 && !mpu.state.conductor) mpu.state.req_mask|=(1<<12);
	}
}

static void UpdateConductor(void) {
	if (mpu.condbuf.value[0]==0xfc) {
		mpu.condbuf.value[0]=0;
		mpu.state.conductor=false;
		mpu.state.req_mask&=~(1<<9);
		if (mpu.state.amask==0) mpu.state.req_mask|=(1<<12);
		return;
	}
	mpu.condbuf.vlength=0;
	mpu.condbuf.counter=0xf0;
	mpu.state.req_mask|=(1<<9);
}

void MPU401_Event(void) {
	/* SOFTMPU */
	Bit8u i;
	if (mpu.mode==M_UART) return;
	/* HardMPU: The record counter runs even while the host has a request
	   to answer. One event is one internal clock. */
	if (mpu.rec.state==R_ON) RecClock();
	/* HardMPU: MIDI CLOCK (F8h) to MIDI OUT at all times unless $32 (section
	   5.2), every timebase/24 internal clocks (timebase is kept divided by 4) */
	if (!mpu.clock.no_rt && ++mpu.clock.mclk_counter>=mpu.clock.timebase/6) {
		mpu.clock.mclk_counter=0;
		MIDI_RawOutByte(0xf8);
	}
	if (!mpu.state.playing) {	/* HardMPU: recording or idle */
		/* CLOCK TO HOST ($95) also while stopped, as a real MPU-PC98 */
		if (mpu.clock.clock_to_host && ++mpu.clock.cth_counter>=mpu.clock.cth_rate) {
			mpu.clock.cth_counter=0;
			QueueByte(MSG_MPU_CLOCK);
		}
		goto next_event;
	}
	if (mpu.state.irq_pending) goto next_event;
	for (i=0;i<8;i++) { /* Decrease counters */
		if (mpu.state.amask&(1<<i)) {
			mpu.playbuf[i].counter--;
			if (mpu.playbuf[i].counter<=0) UpdateTrack(i);
		}
	}               
	if (mpu.state.conductor) {
		mpu.condbuf.counter--;
		if (mpu.condbuf.counter<=0) UpdateConductor();
	}
	if (mpu.clock.clock_to_host) {
		mpu.clock.cth_counter++;
		if (mpu.clock.cth_counter >= mpu.clock.cth_rate) {
			mpu.clock.cth_counter=0;
			mpu.state.req_mask|=(1<<13);
		}
	}
	if (!mpu.state.irq_pending && mpu.state.req_mask) MPU401_EOIHandler();
next_event:
	PIC_RemoveEvents(MPU_EVENT);
	if (!ClockNeeded()) return;	/* HardMPU: play and record both stopped */
	ClockSchedule();
}

static void MPU401_EOIHandlerDispatch(void) {
	if (mpu.state.send_now) {
		mpu.state.eoi_scheduled=true;
                PIC_AddEvent(EOI_HANDLER,1); // Possible a bit longer
	}
	else if (!mpu.state.eoi_scheduled) MPU401_EOIHandler();
}

//Updates counters and requests new data on "End of Input"
void MPU401_EOIHandler(void) {
	Bit8u i=0; /* SOFTMPU */
	mpu.state.eoi_scheduled=false;
	if (mpu.state.send_now) {
		mpu.state.send_now=false;
		if (mpu.state.cond_req) UpdateConductor();
		else UpdateTrack(mpu.state.channel);
	}
	mpu.state.irq_pending=false;
	if (!mpu.state.playing || !mpu.state.req_mask) return;
	do {
		if (mpu.state.req_mask&(1<<i)) {
			QueueByte(0xf0+i);
			mpu.state.req_mask&=~(1<<i);
			break;
		}
	} while ((i++)<16);
}

void MPU401_ResetDone(void) { /* SOFTMPU */
	mpu.state.reset=false;
        if (mpu.state.cmd_pending) {
		MPU401_WriteCommand(mpu.state.cmd_pending-1);
		mpu.state.cmd_pending=0;
	}
}

static void MPU401_Reset(void) {
	Bit8u i,j; /* SOFTMPU */

	mpu.mode=(mpu.intelligent ? M_INTELLIGENT : M_UART);
	PIC_RemoveEvents(EOI_HANDLER);
	mpu.state.eoi_scheduled=false;
	mpu.state.wsd=false;
	mpu.state.wsm=false;
	mpu.state.conductor=false;
	mpu.state.cond_req=false;
	mpu.state.cond_set=false;
	mpu.state.playing=false;
	mpu.state.run_irq=false;
	mpu.state.irq_pending=false;
	mpu.state.cmask=0xff;
	mpu.state.amask=mpu.state.tmask=0;
	mpu.state.midi_mask=0xffff;
	mpu.state.data_onoff=0;
	mpu.state.command_byte=0;
	mpu.state.block_ack=false;
	mpu.clock.tempo=mpu.clock.old_tempo=100;
        mpu.clock.timebase=mpu.clock.old_timebase=120/(RTCFREQ/1000);
	mpu.clock.tempo_rel=mpu.clock.old_tempo_rel=40;
	mpu.clock.tempo_grad=0;
	mpu.clock.clock_to_host=false;
	mpu.clock.cth_rate=60;
	mpu.clock.cth_counter=0;
	ClrQueue();
	mpu.state.req_mask=0;
	mpu.condbuf.counter=0;
	mpu.condbuf.type=T_OVERFLOW;
	for (i=0;i<8;i++) {mpu.playbuf[i].type=T_OVERFLOW;mpu.playbuf[i].counter=0;}

	/* HardMPU: MIDI IN power-up defaults (section 6) */
	PIC_RemoveEvents(MPU_EVENT);
	mpu.clock.midi_metro=12;
	mpu.clock.metro_meas=8;
	mpu.rec.state=R_OFF;
	mpu.rec.counter=0;
	mpu.rec.meas_counter=0;
	mpu.rec.midi_started=false;
	mpu.rec.thru=true;
	mpu.rec.all_thru_off=false;
	mpu.rec.ano_off=false;
	mpu.rec.with_timing=false;
	mpu.rec.mode_mess=false;
	mpu.rec.excl_thru=false;
	mpu.rec.common_to_host=false;
	mpu.rec.rt_to_host=false;
	mpu.rec.bender=false;
	mpu.rec.data_in_stop=false;
	mpu.rec.measure_end=true;
	mpu.rec.rt_affection=true;
	mpu.rec.excl_to_host=false;
	for (i=0;i<16;i++) mpu.rec.prog[i]=0xff;
	mpu.rec.host_status=0;
	for (i=0;i<16;i++) for (j=0;j<16;j++) mpu.rec.notes[i][j]=0;
	mpu.in.status=0;
	mpu.in.pos=0;
	mpu.in.len=0;
	mpu.in.sysex=false;
	mpu.clock.no_rt=false;
	mpu.clock.mclk_counter=0;
	ClockUpdate();	/* F8h runs from reset */
}

/* HardMPU: The internal clock (MPU_EVENT) runs while playing or recording */
static bool ClockNeeded(void) {
	if (mpu.mode!=M_INTELLIGENT) return false;	/* no F8h in UART mode */
	return mpu.state.playing || mpu.rec.state==R_ON || !mpu.clock.no_rt;
}

static void ClockUpdate(void) {
	if (!ClockNeeded()) {PIC_RemoveEvents(MPU_EVENT);return;}
	if (PIC_EventPending(MPU_EVENT)) return;	/* already running */
	mpu.clock.frac=0;
	ClockSchedule();
}

/* HardMPU: Schedule the next internal clock. The period in 4 kHz ticks is
   60000/(tempo*timebase/4); the remainder is carried over so the average
   rate is exact (e.g. 19.33 ticks at tempo 100, timebase 120). */
static void ClockSchedule(void) {
	Bitu new_time,delay;
	if ((new_time=mpu.clock.tempo*mpu.clock.timebase)==0) return;
	delay=(Bitu)MPU401_TIMECONSTANT/new_time;
	mpu.clock.frac+=(Bitu)MPU401_TIMECONSTANT%new_time;
	if (mpu.clock.frac>=new_time) {mpu.clock.frac-=new_time;delay++;}
	PIC_AddEvent(MPU_EVENT,delay);
}

/* HardMPU: Internal clocks per measure, from $E4 and $E6.
   One MIDI clock is timebase/24 internal clocks. */
static Bit16u MeasureLength(void) {
	unsigned long len=(unsigned long)mpu.clock.midi_metro*mpu.clock.metro_meas*
		(mpu.clock.timebase*(RTCFREQ/1000))/24;
	return len>0xffff ? 0xffff : (Bit16u)len;
}

/* HardMPU: One internal clock while recording (called from MPU401_Event) */
static void RecClock(void) {
	Bit16u len;
	/* Overflow first, so a timing byte never reaches 240 (F0h) */
	if (++mpu.rec.counter>=REC_OVERFLOW) {
		QueueRaw(MSG_MPU_OVERFLOW);			/* stands for 240 */
		mpu.rec.counter=0;
	}
	if (mpu.rec.measure_end) {
		len=MeasureLength();
		if (len && ++mpu.rec.meas_counter>=len) {
			mpu.rec.meas_counter=0;
			QueueRaw(mpu.rec.counter);			/* timing byte */
			QueueRaw(MSG_MPU_MEASURE_END);
			mpu.rec.counter=0;
		}
	}
}

/* HardMPU: Prepare to record (section 5.1, 'a'): clear the record counter
   and send the stored PROGRAM CHANGEs of acceptable channels with a dummy
   timing byte of 0. */
static void RecStandby(void) {
	Bit8u ch;
	mpu.rec.counter=0;
	mpu.rec.host_status=0;
	for (ch=0;ch<16;ch++) {
		if (mpu.rec.prog[ch]==0xff) continue;
		if (mpu.state.midi_mask&(1<<ch)) {
			QueueRaw(0);
			QueueRaw(0xc0|ch);
			QueueRaw(mpu.rec.prog[ch]);
		}
		mpu.rec.prog[ch]=0xff;
	}
	if (mpu.rec.state!=R_ON) mpu.rec.state=R_STANDBY;
}

/* HardMPU: Start the record counter */
static void RecStart(void) {
	if (mpu.rec.state==R_ON) return;
	mpu.rec.state=R_ON;
	mpu.rec.counter=0;
}

/* HardMPU: Initialisation */
void MPU401_Init()
{
	/* Initalise PIC code */
	PIC_Init();

	/* Initialise MIDI handler */
        MIDI_Init(CONFIG_SYSEXDELAY,CONFIG_FAKEALLNOTESOFF);
	if (!MIDI_Available()) return;

	mpu.queue_used=0;
	mpu.queue_pos=0;
	mpu.mode=M_UART;

        mpu.intelligent=true; /* Default is on */
	if (!mpu.intelligent) return;

        /* SOFTMPU: Moved IRQ 9 handler init to asm */
	MPU401_Reset();

	/* HardMPU: Receive MIDI on the same UART we send on */
	midi_in_select(CONFIG_MIDIPORT ? true : false);
}

/* HardMPU: Send a MIDI IN message to MIDI OUT (MIDI THRU). The whole
   message goes at once so it doesn't get mixed with played data. */
static void ThruOut(Bit8u* msg, Bit8u len)
{
	Bit8u i;
	for (i=0;i<len;i++) MIDI_RawOutByte(msg[i]);
}

/* HardMPU: Send a voice message to the host after its timing byte (if
   any), with running status like a real MPU-PC98 */
static void HostTiming(void)
{
	if (mpu.rec.state==R_ON) {
		QueueRaw(mpu.rec.counter);		/* leading timing byte */
		mpu.rec.counter=0;
	} else if (mpu.rec.state==R_STANDBY || mpu.rec.with_timing) {
		QueueRaw(0);					/* stand-by, or $34: timing byte 0 */
	}
}

static void HostVoice(Bit8u* msg, Bit8u len)
{
	Bit8u i=0;
	if (msg[0]==mpu.rec.host_status) i=1;	/* running status */
	mpu.rec.host_status=msg[0];
	for (;i<len;i++) QueueRaw(msg[i]);
}

/* HardMPU: MIDI IN TABLE. One bit per channel and key, so ALL NOTES OFF
   can be turned into NOTE OFFs for every held note (a real MPU-PC98 did
   so for 40 notes). */
static void NoteOn(Bit8u ch, Bit8u key)
{
	mpu.rec.notes[ch][key>>3]|=(1<<(key&7));
}

static void NoteOff(Bit8u ch, Bit8u key)
{
	mpu.rec.notes[ch][key>>3]&=~(1<<(key&7));
}

/* ALL NOTES OFF on channel ch: NOTE OFF (9n kk 00) for each held note,
   highest key first; nothing if no notes are held. */
static void AllNotesOff(Bit8u ch, bool tohost)
{
	Bit8u key=128, msg[3];
	while (key--) {
		if (!(mpu.rec.notes[ch][key>>3]&(1<<(key&7)))) continue;
		if (tohost) {
			msg[0]=0x90|ch; msg[1]=key; msg[2]=0;
			HostTiming();
			HostVoice(msg,3);
		}
	}
	for (key=0;key<16;key++) mpu.rec.notes[ch][key]=0;
}

/* HardMPU: A complete MIDI VOICE message from MIDI IN (sections 5.1, 5.5;
   details checked against a real MPU-PC98) */
static void MidiInVoice(Bit8u* msg, Bit8u len)
{
	Bit8u st=msg[0]&0xf0, ch=msg[0]&0x0f;
	bool acceptable=(mpu.state.midi_mask&(1<<ch))!=0;
	bool cc=(st==0xb0);
	/* Control changes 7Ah-7Fh are MODE messages; 7Bh is ALL NOTES OFF */
	bool mode=(cc && msg[1]>=0x7a);
	bool allnotesoff=(cc && msg[1]==0x7b);
	bool tohost=acceptable &&
		(mpu.rec.state!=R_OFF || mpu.rec.data_in_stop);

	/* MIDI THRU: $89 passes all channels. $88 stops the acceptable
	   channels, and with $33 all channels. LOCAL CONTROL (7Ah) is never
	   passed. */
	if ((mpu.rec.thru || (!acceptable && !mpu.rec.all_thru_off)) &&
		!(cc && msg[1]==0x7a) && !(allnotesoff && mpu.rec.ano_off)) ThruOut(msg,len);

	/* MIDI IN TABLE */
	if (st==0x90 && msg[2]) NoteOn(ch,msg[1]);
	else if (st==0x80 || st==0x90) NoteOff(ch,msg[1]);
	else if (allnotesoff) {AllNotesOff(ch,tohost);return;}

	if (!acceptable) return;
	/* Not sent to the host: MODE messages without $35; with BENDER : OFF
	   ($86) after touch, pitch wheel and control changes other than
	   64-95. */
	if (mode) {
		if (!mpu.rec.mode_mess) return;
	} else if (!mpu.rec.bender) {
		if (st==0xa0 || st==0xd0 || st==0xe0) return;
		if (cc && (msg[1]<64 || msg[1]>95)) return;
	}

	if (!tohost) {
		if (st==0xc0) mpu.rec.prog[ch]=msg[1];	/* PROGRAM CHANGE TABLE */
		return;
	}
	HostTiming();
	HostVoice(msg,len);
}

/* HardMPU: MIDI REAL TIME message from MIDI IN */
static void MidiInRealtime(Bit8u val)
{
	if (val==0xfa || val==0xfb || val==0xfc) {
		/* running status goes on after FF FA etc. (as a real MPU-PC98) */
		if (mpu.rec.rt_to_host) {QueueRaw(MSG_MPU_SYSTEM);QueueRaw(val);}
		if (mpu.rec.rt_affection) {
			MIDI_RawOutByte(val);	/* passed through with REAL TIME AFFECTION */
			if (val==0xfc) {
				mpu.rec.midi_started=false;
				if (mpu.rec.state==R_ON) {	/* stop recording: timing byte, DATA END */
					QueueRaw(mpu.rec.counter);
					QueueRaw(MSG_MPU_END);
					mpu.rec.state=R_OFF;
					mpu.rec.counter=0;
					mpu.rec.host_status=0;
					ClockUpdate();
				}
			} else {
				mpu.rec.midi_started=true;
				if (val==0xfa) mpu.rec.meas_counter=0;
				if (mpu.rec.state==R_STANDBY) {RecStart();ClockUpdate();}
			}
		}
	}
	/* F8h (MIDI CLOCK, no MIDI SYNC mode yet), FEh and FFh are dropped */
}

/* HardMPU: A byte received on MIDI IN. Called from the main loop. */
void MPU401_MidiIn(Bit8u val)
{
	cli();	/* the queue and the record counter are also used by the timer interrupt */
	if (mpu.mode==M_UART) {QueueRaw(val);sei();return;}

	if (val>=0xf8) {				/* REAL TIME, may come anywhere */
		MidiInRealtime(val);
	} else if (val==0xf0) {			/* EXCLUSIVE start */
		mpu.in.sysex=true;
		mpu.in.status=0;
		if (mpu.rec.excl_to_host) {QueueRaw(MSG_MPU_SYSTEM);QueueRaw(0xf0);mpu.rec.host_status=0;}
		if (mpu.rec.excl_thru) MIDI_RawOutByte(0xf0);
	} else if (val>=0x80) {			/* any other status */
		if (mpu.in.sysex) {			/* EXCLUSIVE ends with F7h or any status */
			mpu.in.sysex=false;
			if (mpu.rec.excl_to_host) QueueRaw(0xf7);
			if (mpu.rec.excl_thru) MIDI_RawOutByte(0xf7);
			if (val==0xf7) {sei();return;}
		}
		if (val==0xf7) {sei();return;}	/* stray EOX */
		mpu.in.status=val;
		mpu.in.buf[0]=val;
		mpu.in.pos=1;
		switch (val&0xf0) {
			case 0xc0: case 0xd0: mpu.in.len=2; break;
			case 0xf0:
				switch (val) {
					case 0xf2: mpu.in.len=3; break;
					case 0xf3: mpu.in.len=2; break;
					case 0xf6: mpu.in.len=1; break;
					default:   mpu.in.len=0; break;	/* F1h, F4h, F5h: drop */
				}
				break;
			default: mpu.in.len=3; break;
		}
	} else if (mpu.in.sysex) {		/* EXCLUSIVE data */
		if (mpu.rec.excl_to_host) QueueRaw(val);
		if (mpu.rec.excl_thru) MIDI_RawOutByte(val);
		sei();return;
	} else {						/* data byte */
		if (!mpu.in.status || !mpu.in.len) {sei();return;}
		if (mpu.in.pos==0) {mpu.in.buf[0]=mpu.in.status;mpu.in.pos=1;}	/* running status */
		if (mpu.in.pos<3) mpu.in.buf[mpu.in.pos]=val;
		mpu.in.pos++;
	}

	/* A complete message? */
	if (mpu.in.len && mpu.in.pos>=mpu.in.len) {
		Bit8u* msg=mpu.in.buf, i;
		if (msg[0]<0xf0) {
			MidiInVoice(msg,mpu.in.len);
			mpu.in.pos=0;			/* keep running status */
		} else {					/* SYSTEM COMMON */
			if (mpu.rec.common_to_host) {
				mpu.rec.host_status=0;
				QueueRaw(MSG_MPU_SYSTEM);
				for (i=0;i<mpu.in.len;i++) QueueRaw(msg[i]);
			}
			if (!mpu.rec.all_thru_off) ThruOut(msg,mpu.in.len);
			mpu.in.status=0;		/* SYSTEM COMMON cancels running status */
			mpu.in.len=0;
		}
	}
	sei();
}

/* HardMPU: Output a byte to the physical UART */
void output_to_uart(Bit8u val)
{
	if (mpu.config & CONFIG_MIDIPORT)
	{
		UDR1 = val;
	}
	else
	{
		UDR0 = val;
	}
}

/* HardMPU: Wait for UART TX buffer to be empty */
void wait_for_uart()
{
	if (mpu.config & CONFIG_MIDIPORT)
	{
		loop_until_bit_is_set(UCSR1A, UDRE1);
	}
	else
	{
		loop_until_bit_is_set(UCSR0A, UDRE0);
	}
}

/* HardMPU: Check UART TX status, returns 0 for ready */
Bit8u uart_tx_status()
{
	if (mpu.config & CONFIG_MIDIPORT)
	{
		return bit_is_clear(UCSR1A, UDRE1);
	}
	else
	{
		return bit_is_clear(UCSR0A, UDRE0);
	}
}