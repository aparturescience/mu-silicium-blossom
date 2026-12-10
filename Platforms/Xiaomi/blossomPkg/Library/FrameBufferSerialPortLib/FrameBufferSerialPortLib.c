#include <PiDxe.h>

#include <Library/ArmLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/HobLib.h>
#include <Library/SerialPortLib.h>

#include <Resources/font5x12.h>
#include <Resources/FbColor.h>

#include "FrameBufferSerialPortLib.h"

FBCON_POSITION m_Position;
FBCON_POSITION m_MaxPosition;
FBCON_COLOR m_Color;
BOOLEAN m_Initialized = FALSE;
/*
 * TerminalDxe is the only ConOut writer and it talks to this "serial port" in
 * ANSI escape sequences. ClearScreen (ESC[2J) and SetCursorPosition
 * (ESC[<row>;<col>H) therefore have to be interpreted here; if they are just
 * swallowed, every redraw appends text below the previous one and the screen
 * scrolls forever.
 */
STATIC UINTN   m_AnsiState = 0; /* 0: text, 1: after ESC, 2: inside CSI */
STATIC UINTN   m_AnsiParam[4];
STATIC UINTN   m_AnsiIndex;
STATIC BOOLEAN m_AnsiHaveDigit;

UINTN gWidth = FixedPcdGet32(PcdMipiFrameBufferWidth);
// Reserve half screen for output
UINTN gHeight = FixedPcdGet32(PcdMipiFrameBufferHeight);
UINTN gBpp = FixedPcdGet32(PcdMipiFrameBufferPixelBpp);
UINTN gStride = FixedPcdGet32(PcdMipiFrameBufferStride);

// Module-used internal routine
void FbConPutCharWithFactor
(
	char c,
	int type,
	unsigned scale_factor
);

void FbConDrawglyph
(
	char *pixels,
	unsigned stride,
	unsigned bpp,
	unsigned *glyph,
	unsigned scale_factor
);

void FbConReset(void);
void FbConScrollUp(void);
void FbConFlush(void);
void ResetFb(void);

RETURN_STATUS
EFIAPI
SerialPortInitialize
(
	VOID
)
{
	UINTN InterruptState = 0;

	// Prevent dup initialization
	if (m_Initialized) return RETURN_SUCCESS;

	// Interrupt Disable
	InterruptState = ArmGetInterruptState();
	ArmDisableInterrupts();

	// Reset console
	ResetFb();
	FbConReset();

	// Set flag
	m_Initialized = TRUE;

	if (InterruptState) ArmEnableInterrupts();
	return RETURN_SUCCESS;
}

void ResetFb(void)
{
	// Clear current screen.
	char* Pixels = (void*)FixedPcdGet32(PcdMipiFrameBufferAddress);

	// Set to black color.
	for (UINTN i = 0; i < gStride * gHeight; i++)
		Pixels[i] = 0;
}

void FbConReset(void)
{
	// Reset position.
	m_Position.x = 0;
	m_Position.y = 0;

	// Calc max position. The text starts below the top offset, so the last
	// row has to move up by the same amount.
	m_MaxPosition.x = gWidth / (FONT_WIDTH + 1);
	m_MaxPosition.y = (gHeight - 1 - FixedPcdGet32 (PcdMipiFrameBufferTextTopOffset)) / FONT_HEIGHT;

	// Reset color.
	m_Color.Foreground = FB_BGRA8888_WHITE;
	m_Color.Background = FB_BGRA8888_BLACK;
}

void FbConPutCharWithFactor
(
	char c,
	int type,
	unsigned scale_factor
)
{
	char* Pixels;

	if (!m_Initialized) return;

paint:

	if ((unsigned char)c > 127) return;

	if ((unsigned char)c < 32)
	{
		if (c == '\n')
		{
			goto newline;
		}
		else if (c == '\r')
		{
			m_Position.x = 0;
			return;
		}
		else
		{
			return;
		}
	}

	// Save some space
	if (m_Position.x == 0 && (unsigned char)c == ' ' &&
		type != FBCON_SUBTITLE_MSG &&
		type != FBCON_TITLE_MSG)
		return;

	BOOLEAN intstate = ArmGetInterruptState();
	ArmDisableInterrupts();

	Pixels = (void*)FixedPcdGet32(PcdMipiFrameBufferAddress);
	// Start below the front camera hole.
	Pixels += FixedPcdGet32 (PcdMipiFrameBufferTextTopOffset) * gStride;
	Pixels += m_Position.y * ((gStride) * FONT_HEIGHT);
	Pixels += m_Position.x * scale_factor * ((gBpp / 8) * (FONT_WIDTH + 1));

	FbConDrawglyph(
		Pixels,
		gStride / (gBpp / 8),
		(gBpp / 8),
		font5x12 + (c - 32) * 2,
		scale_factor);

	m_Position.x++;

	if (m_Position.x >= (int)(m_MaxPosition.x / scale_factor)) goto newline;

	if (intstate) ArmEnableInterrupts();
	return;

newline:
	m_Position.y += scale_factor;
	m_Position.x = 0;
	if (m_Position.y >= m_MaxPosition.y - scale_factor)
	{
		ResetFb();
		FbConFlush();
		m_Position.y = 0;

		if (intstate) ArmEnableInterrupts();
		goto paint;
	}
	else
	{
		FbConFlush();
		if (intstate) ArmEnableInterrupts();
	}

}

void FbConDrawglyph
(
	char *pixels,
	unsigned stride,
	unsigned bpp,
	unsigned *glyph,
	unsigned scale_factor
)
{
	char *bg_pixels = pixels;
	unsigned x, y, i, j, k;
	unsigned data, temp;
	unsigned int fg_color = m_Color.Foreground;
	unsigned int bg_color = m_Color.Background;
	stride -= FONT_WIDTH * scale_factor;

	for (y = 0; y < FONT_HEIGHT / 2; ++y)
	{
		for (i = 0; i < scale_factor; i++)
		{
			for (x = 0; x < FONT_WIDTH; ++x)
			{
				for (j = 0; j < scale_factor; j++)
				{
					bg_color = m_Color.Background;
					for (k = 0; k < bpp; k++)
					{
						*bg_pixels = (unsigned char)bg_color;
						bg_color = bg_color >> 8;
						bg_pixels++;
					}
				}
			}
			bg_pixels += (stride * bpp);
		}
	}

	for (y = 0; y < FONT_HEIGHT / 2; ++y)
	{
		for (i = 0; i < scale_factor; i++)
		{
			for (x = 0; x < FONT_WIDTH; ++x)
			{
				for (j = 0; j < scale_factor; j++)
				{
					bg_color = m_Color.Background;
					for (k = 0; k < bpp; k++)
					{
						*bg_pixels = (unsigned char)bg_color;
						bg_color = bg_color >> 8;
						bg_pixels++;
					}
				}
			}
			bg_pixels += (stride * bpp);
		}
	}

	data = glyph[0];
	for (y = 0; y < FONT_HEIGHT / 2; ++y)
	{
		temp = data;
		for (i = 0; i < scale_factor; i++)
		{
			data = temp;
			for (x = 0; x < FONT_WIDTH; ++x)
			{
				if (data & 1)
				{
					for (j = 0; j < scale_factor; j++)
					{
						fg_color = m_Color.Foreground;
						for (k = 0; k < bpp; k++)
						{
							*pixels = (unsigned char)fg_color;
							fg_color = fg_color >> 8;
							pixels++;
						}
					}
				}
				else
				{
					for (j = 0; j < scale_factor; j++)
					{
						pixels = pixels + bpp;
					}
				}
				data >>= 1;
			}
			pixels += (stride * bpp);
		}
	}

	data = glyph[1];
	for (y = 0; y < FONT_HEIGHT / 2; ++y)
	{
		temp = data;
		for (i = 0; i < scale_factor; i++)
		{
			data = temp;
			for (x = 0; x < FONT_WIDTH; ++x)
			{
				if (data & 1)
				{
					for (j = 0; j < scale_factor; j++)
					{
						fg_color = m_Color.Foreground;
						for (k = 0; k < bpp; k++)
						{
							*pixels = (unsigned char)fg_color;
							fg_color = fg_color >> 8;
							pixels++;
						}
					}
				}
				else
				{
					for (j = 0; j < scale_factor; j++)
					{
						pixels = pixels + bpp;
					}
				}
				data >>= 1;
			}
			pixels += (stride * bpp);
		}
	}
}

/* TODO: Take stride into account */
void FbConScrollUp(void)
{
	unsigned short *dst = (void*)FixedPcdGet32(PcdMipiFrameBufferAddress);
	unsigned short *src = dst + (gWidth * FONT_HEIGHT);
	unsigned count = gWidth * (gHeight - FONT_HEIGHT);

	while (count--)
	{
		*dst++ = *src++;
	}

	count = gWidth * FONT_HEIGHT;
	while (count--)
	{
		*dst++ = m_Color.Background;
	}

	FbConFlush();
}

void FbConFlush(void)
{
	unsigned total_y;
	unsigned bytes_per_bpp;

	total_y = gHeight;
	bytes_per_bpp = gStride;

	WriteBackInvalidateDataCacheRange(
		(void*)FixedPcdGet32(PcdMipiFrameBufferAddress),
		(bytes_per_bpp * total_y)
	);
}

/*
 * Handle the CSI sequences the console actually sends. Anything else (colors,
 * attributes, mode strings) is ignored, which is what the old code did.
 */
STATIC
VOID
FbConAnsiDispatch (
  IN UINT8  Final
  )
{
  UINTN  Count;
  UINTN  Row;
  UINTN  Column;

  Count = m_AnsiIndex + ((m_AnsiHaveDigit) ? 1U : 0U);

  switch (Final) {
  case 'J':
    /*
     * ESC[2J clears the whole display and ESC[J / ESC[0J do the same from the
     * cursor on, which for this console always means "start clean".
     */
    if ((Count == 0) || (m_AnsiParam[0] != 1)) {
      ResetFb ();
      FbConReset ();
      FbConFlush ();
    }
    break;

  case 'H':
  case 'f':
    Row    = 0;
    Column = 0;
    if ((Count > 0) && (m_AnsiParam[0] > 0)) {
      Row = m_AnsiParam[0] - 1;
    }
    if ((Count > 1) && (m_AnsiParam[1] > 0)) {
      Column = m_AnsiParam[1] - 1;
    }
    if (Row > (UINTN)(m_MaxPosition.y / SCALE_FACTOR)) {
      Row = (UINTN)(m_MaxPosition.y / SCALE_FACTOR);
    }
    if (Column > (UINTN)m_MaxPosition.x) {
      Column = (UINTN)m_MaxPosition.x;
    }
    m_Position.y = (INTN)(Row * SCALE_FACTOR);
    m_Position.x = (INTN)Column;
    break;

  default:
    break;
  }
}

UINTN
EFIAPI
SerialPortWrite
(
	IN UINT8     *Buffer,
	IN UINTN     NumberOfBytes
)
{
	UINT8* CONST Final = &Buffer[NumberOfBytes];
	UINTN  InterruptState = ArmGetInterruptState();
	ArmDisableInterrupts();

	while (Buffer < Final)
	{
		UINT8 c = *Buffer++;

		if (m_AnsiState == 0) {
			if (c == 0x1b) {
				m_AnsiState = 1;
				continue;
			}
			FbConPutCharWithFactor(c, FBCON_COMMON_MSG, SCALE_FACTOR);
			continue;
		}

		if (m_AnsiState == 1) {
			if (c == '[') {
				m_AnsiState = 2;
				m_AnsiIndex = 0;
				m_AnsiHaveDigit = FALSE;
				m_AnsiParam[0] = 0;
				m_AnsiParam[1] = 0;
				m_AnsiParam[2] = 0;
				m_AnsiParam[3] = 0;
			}
			else {
				m_AnsiState = 0;
			}
			continue;
		}

		if (c >= '0' && c <= '9') {
			if (m_AnsiParam[m_AnsiIndex] < 1000U) {
				m_AnsiParam[m_AnsiIndex] = m_AnsiParam[m_AnsiIndex] * 10U + (UINTN)(c - '0');
			}
			m_AnsiHaveDigit = TRUE;
			continue;
		}

		if ((c == ';') || (c == '?') || (c == '>')) {
			if (m_AnsiIndex < 3U) {
				m_AnsiIndex++;
			}
			m_AnsiHaveDigit = FALSE;
			m_AnsiParam[m_AnsiIndex] = 0;
			continue;
		}

		if ((c >= '@') && (c <= '~')) {
			FbConAnsiDispatch(c);
			m_AnsiState = 0;
		}

		/* Intermediate bytes belong to a sequence that is not interpreted. */
	}


	if (InterruptState) ArmEnableInterrupts();
	return NumberOfBytes;
}

UINTN
EFIAPI
SerialPortWriteCritical
(
	IN UINT8     *Buffer,
	IN UINTN     NumberOfBytes
)
{
	UINT8* CONST Final = &Buffer[NumberOfBytes];
	UINTN  CurrentForeground = m_Color.Foreground;
	UINTN  InterruptState = ArmGetInterruptState();

	ArmDisableInterrupts();
	m_Color.Foreground = FB_BGRA8888_YELLOW;

	while (Buffer < Final)
	{
		FbConPutCharWithFactor(*Buffer++, FBCON_COMMON_MSG, SCALE_FACTOR);
	}

	m_Color.Foreground = CurrentForeground;

	if (InterruptState) ArmEnableInterrupts();
	return NumberOfBytes;
}

UINTN
EFIAPI
SerialPortRead
(
	OUT UINT8     *Buffer,
	IN  UINTN     NumberOfBytes
)
{
	return 0;
}

BOOLEAN
EFIAPI
SerialPortPoll
(
	VOID
)
{
	return FALSE;
}

RETURN_STATUS
EFIAPI
SerialPortSetControl
(
	IN UINT32 Control
)
{
	return RETURN_UNSUPPORTED;
}

RETURN_STATUS
EFIAPI
SerialPortGetControl
(
	OUT UINT32 *Control
)
{
	return RETURN_UNSUPPORTED;
}

RETURN_STATUS
EFIAPI
SerialPortSetAttributes
(
	IN OUT UINT64             *BaudRate,
	IN OUT UINT32             *ReceiveFifoDepth,
	IN OUT UINT32             *Timeout,
	IN OUT EFI_PARITY_TYPE    *Parity,
	IN OUT UINT8              *DataBits,
	IN OUT EFI_STOP_BITS_TYPE *StopBits
)
{
	return RETURN_UNSUPPORTED;
}

UINTN SerialPortFlush(VOID)
{
	return 0;
}

VOID
EnableSynchronousSerialPortIO(VOID)
{
	// Already synchronous
}
