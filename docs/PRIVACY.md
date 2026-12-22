# Privacy

Chameleon works entirely on your computer. **It sends nothing to anybody**: no telemetry, no usage statistics, no licence activation, no
update check, no crash upload. No part of it (the broker, the agent in your program, the application, the Visual Studio and VS Code
extensions) opens a network connection. They talk to each other over named pipes that only your Windows account can open.

## What it keeps on your computer

| Where | What | How long |
|---|---|---|
| `%APPDATA%\Chameleon\license.key` | your licence key: licence number, the name it was issued to, number of seats, dates | until you run `cml_broker license remove` |
| `%APPDATA%\Chameleon\trial.json` | the day the trial began | until you delete it |
| `%APPDATA%\Chameleon\ui.json` | the settings of the application | until you delete it |
| `%LOCALAPPDATA%\Chameleon\crashes` | after a crash of the broker or the application: a dump of its threads, loaded modules and stacks. It can contain paths and names from your project | the newest five of each program |
| the session folder (temporary by default) | patches compiled from your code, and compiler output | removed when the broker ends, unless you named a folder yourself |
| the file of `--log`, if you ask for one | what the broker did, with paths and names from your project | until you delete it |

Uninstalling leaves the licence and the settings, so that an update does not lose them. Delete `%APPDATA%\Chameleon` and
`%LOCALAPPDATA%\Chameleon\crashes` to remove everything.

## When you ask for support

`scripts\cml-support.ps1` collects versions, the state of the licence (not the key), the broker's status, crash dumps and the logs you name into a
zip **on your computer**. It sends nothing. Look into the zip, then decide whether to attach it to your message; `-NoDumps` leaves the crash
dumps out.
