<img src="assets/icon.svg" width="64" height="64" alt="">

# deckmux

Use one Blackmagic DeckLink input in several applications at the same time (Linux).

A DeckLink input can normally be opened by one application only. `deckmux serve`
opens it once and offers it as virtual DeckLink inputs, which any number of
applications can capture from as if they were cards. Each application chooses its
own pixel format. Real devices stay available next to the virtual ones.

## Build

Needs g++, make and the [DeckLink SDK](https://www.blackmagicdesign.com/developer/) 16.0 or newer,
unpacked in `~/Downloads` or given as `SDK=/path`. Desktop Video must be installed to
capture from a card.

    make
    sudo make install

## Use

    deckmux devices                          # what is in this computer?
    deckmux serve "DeckLink Mini Recorder"   # share it; leave this running
    deckmux run obs                          # start applications that see it
    deckmux run gst-launch-1.0 decklinkvideosrc ! autovideosink

In the application, choose "DeckLink Mini Recorder (deckmux)". To try it without a
card, share `test`, which produces colour bars.

To make the virtual inputs visible to every application, without `deckmux run`:

    sudo make enable      # undo with: sudo make disable

This does not modify Blackmagic's files. It is also the way to go for applications whose
start script sets its own library path, such as CasparCG.

## Configuration

For more than a quick start, list the inputs in `/etc/deckmux.conf` (or
`~/.config/deckmux.conf`) and run `deckmux serve` without arguments, or
`sudo systemctl enable --now deckmux`.

    [input]
    device = DeckLink Duo (1)    # name or number from 'deckmux devices', or: test
    name = Studio A              # optional; what applications will show

    [input]
    device = DeckLink Duo (2)
    connection = sdi             # sdi, hdmi, optical, component, composite, svideo, ...
    mode = 1080i50               # default: auto, follows the signal
    bits = 8                     # default: 10
    copies = 2                   # for applications that refuse to open one input twice

## Good to know

- The shared card itself is busy while deckmux runs. Select the virtual input instead.
- Settings an application makes on a virtual input do not change the card.
- Without a matching signal, applications get black frames marked "no input source",
  as from a card. They also see this while `deckmux serve` restarts, and then carry on.
- Video, up to 16 audio channels, timecode, VANC packets and HDR metadata are passed on.
  Not supported: 3D, 12-bit RGB, and the old interface for raw VANC lines.
- Any user of the computer can read the shared video, as with the card itself.
- Flatpak and Snap applications are isolated from the system's libraries and do not see
  virtual inputs.

## How it works

Applications find DeckLink devices by loading `libDeckLinkAPI.so`. deckmux provides a
library of that name which passes everything on to Blackmagic's and adds the virtual
inputs. Frames travel from the server through a ring buffer in `/dev/shm`.

`make test` needs no hardware: it lets a virtual input play the role of the card.
