/*  Copyright (C) 2015		 ab0tj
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
 * Based on SoftMPU by bjt which was
 * based on MPU401 code from DOSBox
 *
 */

#include "config.h"
#include "EXPORT.H"
#include <avr/io.h>
#include <avr/builtins.h>
#include <avr/interrupt.h>
#include <util/delay.h>

// function prototypes
void send_isa_byte(unsigned char byte);
unsigned char recv_isa_byte();
void recv_ctl_byte();

// MIDI IN receive buffer, filled by the UART RX interrupt.
// One MIDI byte takes 320us; the UART itself only holds two.
#define MIDI_IN_BUF	64			// must be a power of 2
static volatile Bit8u midi_in_buf[MIDI_IN_BUF];
static volatile Bit8u midi_in_head;	// written by the interrupt
static Bit8u midi_in_tail;			// written by the main loop

static inline void midi_in_store(Bit8u status, Bit8u data)
{
	// FE: framing error, the byte is garbage. DOR: bytes were lost before
	// this one, but this one is good. Bit positions are the same for both UARTs.
	if (status & (1<<FE0)) return;
	Bit8u next = (midi_in_head + 1) & (MIDI_IN_BUF - 1);
	if (next == midi_in_tail) return;	// buffer full, drop
	midi_in_buf[midi_in_head] = data;
	midi_in_head = next;
}

ISR(USART0_RX_vect)
{
	Bit8u status = UCSR0A;	// read status before data
	midi_in_store(status, UDR0);
}

ISR(USART1_RX_vect)
{
	Bit8u status = UCSR1A;
	midi_in_store(status, UDR1);
}

// Listen on UART1 (uart1 = true) or UART0 (the MIDI port), not both,
// so the two streams don't get mixed.
void midi_in_select(bool uart1)
{
	Bit8u sreg = SREG;	// called before and after sei() in main()
	cli();
	if (uart1) {
		UCSR0B &= ~((1<<RXEN0)|(1<<RXCIE0));
		UCSR1B |= (1<<RXEN1)|(1<<RXCIE1);
	} else {
		UCSR1B &= ~((1<<RXEN1)|(1<<RXCIE1));
		UCSR0B |= (1<<RXEN0)|(1<<RXCIE0);
	}
	midi_in_tail = midi_in_head;	// drop anything left from before
	SREG = sreg;
}

int main(void)
{
	// init GPIO
	PORTB = 0b11111000;	// bits 0-2 are driven externally
	DDRB  = 0b00011000;	// data read and data write latches
	PORTC = 0b11111111;	// pullups enabled
	PORTD = 0b11111111;	// pullups enabled
	
	// are we in the programming jig?
	if (~PINC & PIN_TEST)
	{
		DDRC = 0b01000000;	// LED pin output
		
		for (;;)	// blink the LED
		{
			PORTC &= ~PIN_LED;
			_delay_ms(125);
			PORTC |= PIN_LED;
			_delay_ms(125);
		}
	}
	
	// init UART
	UCSR0B = (1<<TXEN0);	// RX is turned on by midi_in_select()
	UCSR1B = (1<<TXEN1);
	UBRR0  = BAUD_MIDI;
	UBRR1  = BAUD_UART;
	
	// init timer
	TCCR1B |= (1<<WGM12)|(1<<CS10);	// timer1 ctc mode, no prescaler
	TIMSK1 |= (1<<OCIE1A);			// enable ctc interrupt
	OCR1A   = F_CPU / RTCFREQ - 1;	// ctc value
	
	// init emulator
	MPU401_Init();
	
	// enable interrupts
	sei();
	
    for(;;)	// main loop
    {
		// do isa i/o
		if (QueueUsed() && (~PINB & PIN_DSR)) {
			send_isa_byte(MPU401_ReadData());		// send data if there's any in the buffer
		}
		if (PINB & PIN_CRR) {		// isa control input latch is full
			MPU401_WriteCommand(recv_isa_byte());
		}
		if (PINB & PIN_DRR) {		// isa data input latch is full
			MPU401_WriteData(recv_isa_byte());
		}
		// do midi i/o
		send_midi_byte();				// see if we need to send a byte
		if (midi_in_tail != midi_in_head) {	// a byte came in on MIDI IN
			Bit8u data = midi_in_buf[midi_in_tail];
			midi_in_tail = (midi_in_tail + 1) & (MIDI_IN_BUF - 1);
			MPU401_MidiIn(data);
		}
    }
}

void send_isa_byte(Bit8u byte) {
	cli();							// disable interrupts
	DDRA = 0xff;					// set porta to output
	PORTA = byte;					// output byte on porta
	PORTB &= ~PIN_IDW;				// lower IDW
	__builtin_avr_delay_cycles(3);	// wait for logic to stabilize
	PORTB |= PIN_IDW;				// raise IDW
	DDRA = 0;						// set the port back to input
	sei();							// re-enable interrupts
}

unsigned char recv_isa_byte() {
	unsigned char temp;
	cli();							// disable interrupts
	PORTB &= ~PIN_IDR;				// lower IDR
	__builtin_avr_delay_cycles(3);	// wait for i/o to settle
	temp = PINA;					// capture what we find there
	PORTB |= PIN_IDR;				// raise IDR
	sei();							// re-enable interrupts
	return temp;					// report back with the results
}