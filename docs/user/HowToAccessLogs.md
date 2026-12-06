# How to Access Logs

Use this when you need to review the logs to determine an issue or provide them to a Lichii maintainer.

**[See here](https://evilperson1337.notion.site/How-to-Access-Logs-2b057c2edaf68105a281fe1688a332d4) for an illustrated guide.**

---

## Pre-Requisites

- Lichii installed and run at least once

---

## Steps

###  Windows

*By default the Lichii folder is stored in your AppData `C:\Users\<USER>\AppData\Roaming\lichii` (`%APPDATA%\lichii`) and the logs are in its `log` folder, or in the local **user** folder if you have a portable installation.*

<aside>

1. Open Lichii.
2. Navigate to *File > Open Lichii Folders > Log Folder*, a Windows explorer window will appear.
3. Your log files are now here for your review or upload.
</aside>

### Linux and Steam Deck

*By default the Lichii folder is stored in `~/.local/share/lichii` (on a Steam Deck, `/home/deck/.local/share/lichii`) and the logs are in its `log` folder, or in the local **user** folder if you have a portable installation. If `XDG_DATA_HOME` is set, the folder is `lichii` under it instead.*

<aside>

1. Open Lichii.
2. Navigate to *File > Open Lichii Folders > Log Folder*, a file explorer window will appear.
3. Your log files are now here for your review or upload.
</aside>

### macOS

*By default the Lichii folder is `~/.local/share/lichii` and the logs are in its `log` folder, or in the local **user** folder if you have a portable installation.*

<aside>

1. Open Lichii.
2. Navigate to *File > Open Lichii Folders > Log Folder*, a Finder window will appear.
3. Your log files are now here for your review or upload.
</aside>

### Which file is which

Lichii starts a new log every time it launches. `eden_log.txt` is the current session and `eden_log.txt.old.txt` is the previous one, so copy the log you need before you launch Lichii again.

### Android

*Logs are stored in the application data, so you wouldn't be able to access the files directly without a rooted device.*

<aside>

1. Open the Eden application on your device.
2. Navigate to *Settings > Share Debug Logs.* You can either save it to your device or send it through some other manner supported by your device.
</aside>
