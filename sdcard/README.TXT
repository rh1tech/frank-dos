FRANK DOS: the SD card
======================

Copy everything in this folder to the root of a FAT32 or exFAT card. The
card is then drive C:, with no disk images.

  CONFIG.SYS, AUTOEXEC.BAT   the start-up files; change them as you like
  DOS                        Volkov Commander (VC), EDIT, MEM, XCOPY,
                             DELTREE, CTMOUSE
  GAMES                      your games, a folder each (README.TXT there)
  frankdos\frankdos.ini      boot=sd: makes the card drive C:

The kernel and COMMAND.COM are in the firmware. No game is included.

A card that already has disk images (a frank-386 card, or images chosen in
the Disk Manager): leave frankdos\frankdos.ini out, or the images are not
used. The card is then H:.

Settings are changed on the board: Ctrl+Alt+F12 is Setup, Ctrl+Alt+F11 the
Disk Manager. They are saved on the card in the folder .config.

Volkov Commander is under the BSD licence (DOS\VC_LIC.TXT), the other
programs in DOS under the GPL 2 (DOS\COPYING.TXT); their sources are in the
FreeDOS 1.3 packages:
https://www.ibiblio.org/pub/micro/pc-stuff/freedos/files/repositories/1.3/base/
