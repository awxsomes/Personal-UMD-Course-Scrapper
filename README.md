# UMD seat watcher

Checks Testudo's Schedule of Classes every few seconds and sends an ntfy push
(and email) when a watched section has an open seat. Windows, C++, no
dependencies beyond the Visual Studio Build Tools.

## Use

1. Copy `config.example.txt` to `config.txt` and fill it in.
2. List sections in `courses.txt`, one per line. `CMSC320-0201` watches one
   section, `CMSC320` watches all of them. Edits apply while it is running.
3. `.\build.bat`
4. `.\watcher.exe --test` sends a test alert.
5. `.\watcher.exe` runs until Ctrl+C.

You get one alert each time a section goes from full to open, plus one at
startup if it is already open. Failed pushes are retried.

The PC must stay on and online. The watcher blocks idle sleep, but closing a
laptop lid can still put it to sleep.

## Email

ntfy.sh only emails verified addresses, so this needs a free account:

1. Sign up at https://ntfy.sh/app and verify your email under Account.
2. Create an access token on the same page.
3. Put it in `config.txt` as `ntfy_token = tk_...`

Free accounts get 5 emails a day. If an email is refused, the push is still sent.

## Settings

- `term`: year + month, e.g. `202701` is Spring 2027, `202708` is Fall 2027.
- `interval_seconds`: time between checks (minimum 1). All courses share one
  request. Very low values risk UMD blocking your IP.
