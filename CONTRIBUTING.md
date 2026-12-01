# Contributing to VegasLink

Thanks for helping. Bug reports, testing on different hardware and pull requests are all welcome.

## The rules

- **No game files, ever.** Nothing from Rainbow Six Vegas may be added in a pull request, an issue or a
  comment: not the executable, the title update, disc files, textures, sounds, decrypted or decompressed
  images, the code XenonRecomp generates from them, or dumps of the game's memory. Pull requests with any of
  it are closed.
- **No help finding the game.** Don't ask for, link to or point anyone at copies of the game or its title
  update. Issues and comments that do are closed. Players use their own copy.
- **Keep it free.** VegasLink is non-commercial. Don't add anything that charges for it, or ties it to
  donations or ads.
- **No keys or secrets.** Relay keys, host secrets and anything like them stay out of the repository and
  out of logs you post (check `vegaslink.log` before attaching it).

## Pull requests

- Keep each one to one change, and say what it fixes and how you tested it.
- Match the code around you: its style, and comments that say why, not just what.
- Run the tests your change touches: `port/runtime/tests/run.sh`, `port/gpu/tests/run.sh`,
  `make test` in `crossplay/` (the console code must stay C89 and also compile as C++98).
- Changes to the console plugin or the relay protocol must keep working with consoles and relays already
  out there, or say clearly that they don't.
- By sending a pull request, you agree to your code being released under the MIT license (LICENSE).

## Reporting bugs

Open an issue with what happened, what you expected, where in the game, your CPU and GPU, and
`vegaslink.log` from `%LOCALAPPDATA%\VegasLink`. Screenshots of the problem help.
