# Getting your game files

VegasLink needs two things from **your own** copy of Tom Clancy's Rainbow Six Vegas for the Xbox 360:

1. **The game disc**, as a disc image (`.iso`) or as the folder of files copied from it.
2. **The game's title update**, the update your Xbox 360 downloaded for the game.

VegasLink's setup window checks both and refuses anything that isn't the original, unmodified release it's
built from. Please don't download these files from anywhere: use the disc and console you own.

## 1. The disc

Any complete image of your disc works: a full disc dump (XGD2) or an image of the game partition only.
Common ways to make one from your own disc:

- **On an Xbox 360 with homebrew (RGH/JTAG):** a file manager such as Aurora or XeXMenu can copy the disc to
  the console's drive. Copy the resulting folder (it holds `default.xex`, `Engine`, `KellerGame`, `Linear`)
  to your PC over FTP or USB, and choose it with **Folder...** in setup.
- **With a compatible DVD drive** (one whose firmware can read Xbox 360 discs), dumping software can make
  an `.iso` of your disc; choose it with **Disc image...** in setup.

Setup copies only what the game uses (it leaves out the console's system update, `$SystemUpdate`).

## 2. The title update

Your console downloads the title update the first time the game is played online. On the console's hard
drive it's kept, usually, in:

```
Hdd1:\Content\0000000000000000\555307D6\000B0000\
```

The file in there is an update package (its name is a long string of letters and numbers). Give setup
either:

- **the package itself**: setup reads `default.xexp` out of it; or
- **`default.xexp`**, if you've already taken it out of the package with a tool such as Velocity or Horizon.

On a console with homebrew, a file manager or FTP can copy it to your PC.

If setup says the title update isn't the right one, check it's Rainbow Six Vegas's (title ID 555307D6) and
the latest one your console downloaded for the game.

## Problems

- **"Not the disc version VegasLink is built from":** your disc is a different release or region than the
  one VegasLink is built from, or the image is incomplete or modified. Make a fresh image.
- **Not enough space:** the game needs about 7 GB beside VegasLink.exe.
