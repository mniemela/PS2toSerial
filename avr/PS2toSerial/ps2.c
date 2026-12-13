/*
 * ps2.c
 *
 * Created: 4.1.2026 14.05.25
 *  Author: Mikael Niemelä
 */ 


#include <avr/io.h>
#include <avr/interrupt.h>
#include <util/parity.h>

#include "ps2.h"
#include "uart.h"
#include "constants.h"
#include <util/delay.h>

#include "ringbuf.h"

char ps2TxBuf_array[PS2_TX_BUF_SIZE];
char rxArray[4];

struct ringBuffer ps2TxBuf;

static void (*handleOverflow)();
static void (*handleRxByte)(char);

static void handleRx();
static void handleResponse(char);

volatile static char mouseType = 0;
volatile static uint8_t firstByteReceived = 0;
static char parityAndStopBits;
static char previousSentByte;
volatile static uint8_t bytesReceived = 0;
static uint8_t sampleRate = 0;
static uint8_t resolution = 0;
static uint8_t highSpeedUart = 0;

volatile static uint8_t skipped = 0;
volatile static uint8_t mergePackets = 0;
static char previous4thByte = 0;
volatile static uint8_t previousButtons = 0;
volatile static int16_t previousXMovement = 0;
volatile static int16_t previousYMovement = 0;
volatile static int8_t previousZMovement = 0;

static inline char reverse(char byte) {
	uint8_t maskUp = 0x01;
	uint8_t maskDown = 0x80;
	uint8_t result = 0;
	for (; maskDown; maskDown >>= 1, maskUp <<= 1) {
		if (byte & maskUp)
			result |= maskDown;
	}
	return result;
}

static inline int8_t convertTo8Bit2sComplement(uint8_t sign, uint8_t value) {
	if (sign) {
		if (value & 0x80) {
			return (int8_t)value;
		}
		else {
			return -127;
		}
	}
	else if (value > 127) {
		return 127;
	}
	else {
		return (int8_t)value;
	}
}

static inline int8_t truncateTo8BitInt(int16_t value) {
	if (value > 127) {
		return 127;
	}
	else if (value < -127) {
		return -127;
	}
	else {
		return (int8_t)value;
	}
}

//wheel movement is represented by 4 bit int
static inline char truncateTo4BitInt(int8_t value) {
	if (value > 7)
		value = 7;
	else if (value < -8)
		value = -8;
	return (((uint8_t)value & 0x80) >> 4) | ((uint8_t)value & 0x0F);
}

static void sendPacket(uint8_t buttons, int8_t xMovement, int8_t yMovement, uint8_t asCallback) {
	int16_t accumulatedX = previousXMovement;
	int16_t accumulatedY = previousYMovement;
	int8_t accumulatedZ = previousZMovement;
	uint8_t accumulatedButtons = previousButtons;
	
	previousXMovement = 0;
	previousYMovement = 0;
	previousZMovement = 0;
	previousButtons = 0;
	
	//enable interrupts so that this won't mess up anything timing-critical
	sei();

	buttons |= accumulatedButtons;
	xMovement = accumulatedX ? truncateTo8BitInt(accumulatedX + xMovement) : xMovement;
	yMovement = accumulatedY ? truncateTo8BitInt(accumulatedY + yMovement) : yMovement;
	
	char byte1 = (1<<6) | ((buttons & 0x01)<<5) | ((buttons & 0x02)<<3) | (((char)yMovement & 0xC0)>>4) | (((char)xMovement & 0xC0)>>6);
	char byte2 = xMovement & 0x3F;
	char byte3 = yMovement & 0x3F;
	char byte4 = (buttons & 0x04) << 3;
	
	addTxData(byte1);
	addTxData(byte2);
	addTxData(byte3);

	if (mouseType == '3' && (byte4 || previous4thByte)) {
		addTxData(byte4);
		previous4thByte = byte4;
	}
	else if (mouseType == 'Z' && asCallback) {
		// need to add fourth packet if using wheel mouse
		addTxData(byte4 | truncateTo4BitInt(accumulatedZ));
	}
	startTx();
	mergePackets = 0;
}

static void handleStream(char c) {
	rxArray[bytesReceived] = c;
	bytesReceived++;
	if (bytesReceived == 2 && rxArray[0] == 0xAA && rxArray[1] == 0) {
		//this is a workaround for KVM switches that apparently decide to
		//regularly reset in the middle of normal operation.
		//in theory these could be part of a normal movement packet,
		//so we need to wait a bit to see whether next byte comes
		
		TIFR = 1 << OCF1B;
		TIMSK |= 1 << OCIE1B;
	}
	else if (bytesReceived == 3) {
		//disable interrupt for KVM workaround
		TIMSK &= ~(1 << OCIE1B);
		
		if (mouseType == '3') {
			// no fourth byte coming if not wheeled mouse
			bytesReceived = 0;
		}
		
		// if movement is too large, just use maximum value that fits (two's complement!)
		uint8_t xSign = rxArray[0] & 0x10;
		uint8_t ySign = rxArray[0] & 0x20;
		int8_t xMovement = convertTo8Bit2sComplement(xSign, rxArray[1]);
		int8_t yMovement = convertTo8Bit2sComplement(ySign, rxArray[2]) * -1;
		uint8_t buttons = (rxArray[0] & 0x01) | (rxArray[0] & 0x02) | (rxArray[0] & 0x04);
		
		// some KVM switches ignore command to set sample rate and buffer can get full in
		// 1200 baud mode. combine several packets into one in that case
		if (!highSpeedUart && (mergePackets || (getUsedBuffer() > 0))) {
			previousXMovement += xMovement;
			previousYMovement += yMovement;
			previousButtons |= buttons;
			skipped = 1;
			// a callback is needed so that the last packet will be sent after tx is complete
			// if using a wheel mouse, do this after fourth packet has arrived
			if (mouseType == '3') {
				mergePackets = 1;
				setCallback(&sendPacket);
			}
		}
		else {
			sendPacket(buttons, xMovement, yMovement, 0);
		}
	}
	else if (bytesReceived == 4) {
		bytesReceived = 0;
		
		// it's possible that wheel movement data is received after packet has been sent
		// to serial. this can happen when serial transmission is complete after 3rd byte
		// has been received. this can only happen when merging packets as a KVM workaround
		if (skipped) {
			int8_t wheelMovement = 0;
		
			//convert to int8_t
			if (rxArray[3] & 0xF8)
				wheelMovement = (int8_t)(0xF8 | (rxArray[3] & 0x07));
			else
				wheelMovement = (int8_t)(rxArray[3] & 0x07);
			previousZMovement += wheelMovement;
			
			skipped = 0;
			mergePackets = 1;
			setCallback(&sendPacket);
			return;
		}
		
		char byte4 = (((rxArray[0] | previousButtons) & 0x04) << 2) | (rxArray[3] & 0x0F);
		previousZMovement = 0;
		addTxData(byte4);
		startTx();
	}
}

static inline void clearFlagsEnableStartConditionDetection() {
	USISR = (1<<USISIF) | (1<<USIOIF);
	USICR = (1<<USISIE) | (1<<USIWM1) | (1<<USICS1);
}

static inline void waitUntilPinDown(uint8_t mask) {
	uint8_t timeOut = 255;
	do {
		_delay_us(1);
		timeOut--;
	}
	while (timeOut && (PINB & mask));
}

static void handleTxEnd() {
	//release SDA
	DDRB = DDRB & ~(1<<PB5);
	
	//disable overflow and start condition interrupts, enable interrupts for other stuff
	USICR = (1<<USIWM1) | (1<<USICS1);
	sei();
	
	// wait so that SDA has had time to rise
	_delay_us(5);
	
	//wait until SDA low
	waitUntilPinDown(1<<PB5);
	
	//wait until SCL low
	waitUntilPinDown(1<<PB7);
	
	//wait until SDA and SCL released
	for(uint8_t i = 0; i<255; i++) {
		_delay_us(1);
		if ((PINB & (1<<PB5)) && (PINB & (1<<PB7))) {
			break;
		}
	}
	
	clearFlagsEnableStartConditionDetection();
}

static void handleTx2ndByte() {
	USIDR = parityAndStopBits;
	//set counter so it overflows after remaining bits and clear overflow flags
	//there's 3 clock edges until parity and stop bits have been sent
	USISR = (1<<USISIF) | (1<<USIOIF) | 13;
	handleOverflow = &handleTxEnd;
}

static void startPs2Tx(char c) {
	
	//clear status flags and counter, disable overflow and start condition interrupt, enable interrupts for other stuff
	//change to rising edge mode
	USISR = (1<<USISIF) | (1<<USIOIF);
	USICR = (1<<USIWM1) | (1<<USICS1);
	USIDR=0xFF;
	handleRxByte = &handleResponse;
	previousSentByte = c;
	sei();
	
	// some delay just in case
	_delay_us(10);
	
	//set SCL as output, bring SCL down for 100us
	PORTB = PORTB & ~(1<<PB7);
	DDRB = DDRB | (1<<PB7);
	_delay_us(100);
	
	char data = reverse(c);
	
	//odd parity needed
	if (parity_even_bit(data))
		parityAndStopBits = 0b01111111;
	else
		parityAndStopBits = 0b11111111;
	
	//bring SDA low
	PORTB = PORTB & ~(1<<PB5);
	DDRB = DDRB | (1<<PB5);
	_delay_us(10);
	//release SCL
	DDRB = DDRB & ~(1<<PB7);
	_delay_us(10);
	
	USIDR = data;
	
	//wait until SCL is low
	for(uint16_t i = 0; i<5100; i++) {
		_delay_us(3);
		if (!(PINB & (1<<PB7))) {
			_delay_us(3);
			break;
		} else if (i > 5000) {
			//mouse didn't take clk low within 15ms, do a hard reset to it
			DDRB = DDRB & ~(1<<PB5);
			resetMouse();
			return;
		}
	}
	
	//set PORTB5 to 1, so that SDA value depends on shift register
	PORTB = PORTB | (1<<PB5);
	
	//clear status flags and counter, enable overflow interrupt
	//there's 16 clock edges until all data bits have been sent
	USISR = (1<<USISIF) | (1<<USIOIF);
	USICR = (1<<USIOIE) | (1<<USIWM1) | (1<<USICS1);
	handleOverflow = &handleTx2ndByte;
}

static void setSampleRateAndResolution() {
	add(&ps2TxBuf, sampleRate);
	add(&ps2TxBuf, 0xE8);
	add(&ps2TxBuf, resolution);
	add(&ps2TxBuf, 0xF4);
	startPs2Tx(0xF3);
}

static void handleInit(char c) {
	if (c == 0xAA) {
		//enable timer1
		TCCR1B = (1<<WGM12) | (1<<CS12) | (1<<CS10);
	} else if (c == 0x00) {
		mouseType = '3';
		
		//check if wheel mouse only if in high speed mode or using 
		//sample rate 20
		if (!highSpeedUart && sampleRate != 20) {
			setSampleRateAndResolution();
			return;
		}
		
		add(&ps2TxBuf, 200);
		add(&ps2TxBuf, 0xF3);
		add(&ps2TxBuf, 100);
		add(&ps2TxBuf, 0xF3);
		add(&ps2TxBuf, 80);
		add(&ps2TxBuf, 0xF2);
		startPs2Tx(0xF3);
	} else {
		//shoudn't happen, reset mouse with command
		startPs2Tx(0xFF);
	}
}

static void handleResponse(char c) {
	if (c == 0xFA) {
		if (elements(&ps2TxBuf) > 0) {
			startPs2Tx(remove(&ps2TxBuf));
		} else if (previousSentByte == 0xFF) {
			handleRxByte = &handleInit;
		} else if (previousSentByte != 0xF2) {
			handleRxByte = &handleStream;
		}
	} else if (c == 0xFC) {
		resetMouse();
	} else if (c == 0x00) {
		//set sample rate and enable streaming
		setSampleRateAndResolution();
	} else if (c == 0x03) {
		mouseType = 'Z';
		setSampleRateAndResolution();
	} else if (c == 0xFE) {
		startPs2Tx(previousSentByte);
	}
}

void ps2_init(uint8_t sampleRate_, uint8_t resolution_, uint8_t highSpeedUart_) {
	
	//init timer1 for interrupt every 2s, but don't start it yet
	OCR1A = (uint16_t)((F_CPU) * 2.0 / 1024 + 0.5);
	TCCR1B = 1 << WGM12;
	
	//also init an interrupt 5ms after timer reset
	//as a KVM workaround, but don't enable it yet
	OCR1B = (uint16_t)((F_CPU) * 0.005 / 1024 + 0.5);
	
	TIMSK |= 1 << OCIE1A;

	sampleRate = sampleRate_;
	resolution = resolution_;
	highSpeedUart = highSpeedUart_;
	init_buf(&ps2TxBuf, PS2_TX_BUF_SIZE, ps2TxBuf_array);
	
	clearFlagsEnableStartConditionDetection();
	handleRxByte = &handleInit;
}

void clearPS2PacketData() {
	bytesReceived = 0;
	firstByteReceived = 0;
	previousButtons = 0;
	previousXMovement = 0;
	previousYMovement = 0;
	previousZMovement = 0;
	previous4thByte = 0;
	mergePackets = 0;
	skipped = 0;
	setCallback(0);
}

void resetMouse() {
	mouseType = 0;
	clearPS2PacketData();
	empty(&ps2TxBuf);
	
	//stop timer1
	TCCR1B = 1 << WGM12;
	
	//don't do anything else if power is already off due to overcurrent protection
	if (PORTB & (1<<PB4))
		return;
		
	//turn off power
	PORTB = PORTB | (1<<PB4);
	_delay_ms(500);
	clearFlagsEnableStartConditionDetection();
	PORTB = PORTB & ~(1<<PB4);
	handleRxByte = &handleInit;
}

inline char getMouseType() {
	return mouseType;
}

static void handleRx() {
	static char previousByte = 0;
	static uint8_t retryCount = 0;
	if (firstByteReceived) {
		//clear timer1 counter as mouse is alive
		TCNT1 = 0;
		//first byte has start bit and data bits 0-6
		//second byte has most significant bit, parity and stop bit in it
		char secondByte = USIDR;
		char receivedData = (previousByte << 1) + ((secondByte & 0x04) >> 2);
		clearFlagsEnableStartConditionDetection();
		firstByteReceived = 0;
		if (parity_even_bit(receivedData) == (secondByte & 0x02) >> 1) {
			if (retryCount < 3) {
				startPs2Tx(0xFE); //ask for resend
				retryCount++;
			} else {
				retryCount = 0;
				resetMouse();
			}
		} else {
			retryCount = 0;
			handleRxByte(reverse(receivedData));
		}
	} else {
		//set counter so it overflows after remaining bits and clear overflow flags
		//there are 6 clock edges left, so 10 + 6 will cause an overflow interrupt
		USISR = (1<<USISIF) | (1<<USIOIF) | 10;
		previousByte = USIDR;
		firstByteReceived = 1;
	}
}

ISR(USI_START_vect) {
	//wait until SCL low. if timings are tight, might not arrive here until it's already gone down
	waitUntilPinDown(1<<PB7);
	
	//clear timer1 counter as mouse is alive
	TCNT1 = 0;
	
	//clear counter and start condition interrupt flag, enable overflow interrupt
	//set counter to 1 because we already waited until SCL got low
	USISR = (1<<USISIF) | (1<<USIOIF) | 1;
	USICR = (1<<USIOIE) | (1<<USIWM1) | (1<<USICS1);
	handleOverflow = &handleRx;
}

ISR(USI_OVERFLOW_vect) {
	handleOverflow();
}

ISR(TIMER1_COMPA_vect) {
	//discard previous bytes after 2s...
	clearPS2PacketData();
	
	// send enable data reporting to check if mouse is still attached,
	// as it shouldn't do anything except make mouse reply an ack
	startPs2Tx(0xF4);
}

ISR(TIMER1_COMPB_vect) {
	//discard previous bytes if KVM decided to reset in the middle of
	//operation
	clearPS2PacketData();
	
	//disable interrupt for KVM workaround
	TIMSK &= ~(1 << OCIE1B);
	handleInit(0);
}