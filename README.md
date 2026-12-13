# FM Radio

Native Qt 6 Widgets application for the Hauppauge HVR2255 (0070:f111) FM receiver.
Requires Qt 6 Multimedia, FFmpeg, and radio-support for the running kernel.

Connect an FM antenna to the separate FM socket. Open **FM Radio** from KDE's
application menu, set a frequency, and click **Listen**. Click **Stop** before
watching TV. Stop TV playback/recording before starting FM. Switching stations
and switching between TV and FM require no module reload or administrator prompt.

Six favorite buttons are always shown. The first defaults to 98.9 The Bear.
Click an empty button to save the current station. Right-click a button to save,
rename, or clear it. Settings persist between launches in Qt's user settings.
The LCD shows frequency, saved station name, mono/stereo, and received signal.
The L/R bars measure actual decoded audio before the app's volume/mute control;
noise also moves the bars. They are not a reception-quality indication.
There is no song metadata or Internet station lookup.

The app opens /dev/radioX for V4L2 tuning and the matching first /dev/videoX for
MPEG audio, decoded by FFmpeg and played by QAudioSink. It never loads/unloads a
kernel module or changes TV channels. Standard video-group device permissions
apply. Only one app instance runs at a time. Idle windows do not hold the card.

Build: cmake -S . -B build && cmake --build build
Install: DESTDIR=/your/staging/path cmake --install build
Hardware tests are opt-in: RADIO_HARDWARE_TEST=1 with the radio-tests target.
# Voncloft-Radio

## Auto seek

**Seek Previous** and **Seek Next** start listening if necessary, scan the US FM
channel grid in 0.2 MHz steps, and wrap around the band. The app mutes audio while
searching. **Cancel Seek** returns to the frequency where the search began.
If no sufficiently strong signal is found, that original frequency is restored.
Manual tuning is still available for weaker signals and other channel spacing.

The scan reads the tuner's real signal strength and requires two stable readings
at or above 25 dBuV. The threshold follows the Si4702 recommended RSSI setting in
[Skyworks AN230](https://www.skyworksinc.com/-/media/Skyworks/SL/documents/public/application-notes/AN230.pdf).
Seeking runs on the receiver thread, so the window stays responsive and Stop
releases the tuner. No extra firmware, module reload, or network access is used.
