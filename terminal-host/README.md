# Terminal machine, Pi side

The `-e terminal` firmware turns the PaperS3 into an e-ink monitor for a
Raspberry Pi's Linux console. The keyboard is paired with the Pi and types
into its own console; `eink_term.py` reads what the foreground console shows
(`/dev/vcsu` for characters, `/dev/vcsa` for attributes and the cursor) and
sends the changed rows to the PaperS3 over USB serial. The protocol is in
`editor/src/terminal/term_proto.h`.

The Pi has to be the USB host: the PaperS3 shows up as `/dev/ttyACM0` and
charges from the Pi. On a Pi Zero 2 W that means the middle USB port in host
mode (`dtoverlay=dwc2,dr_mode=host`) and power on the PWR port.

## Install

On the Pi, from this folder:

    sudo sh install.sh

It copies the two scripts to `/usr/local/lib/eink-term/` and enables
`fsp-terminal.service`, which waits for the PaperS3 and reconnects by itself.
The console is resized to 80x24 on connect.

## Testing without the board

    sudo ./eink_term.py --port /dev/pts/N --once    # one full screen to a pty
    ./term_view.py /dev/pts/M                       # the other end: prints the grid

`term_view.py` applies the frames the way the firmware does and prints the
screen after every FLUSH.
