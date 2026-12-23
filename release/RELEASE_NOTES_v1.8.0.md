# PrintSphere v1.8.0

Changes since v1.7.9

- Reduced the risk of AMOLED display freezes and made swiping between pages smoother. [#57](https://github.com/cptkirki/PrintSphere/issues/57)
- The progress ring now shows the last known value for up to five minutes if printer updates stop. [#58](https://github.com/cptkirki/PrintSphere/issues/58)
- Fixed repeated print-start sounds and incorrect switches between preheating and printing. [#56](https://github.com/cptkirki/PrintSphere/issues/56)
- LAN and cloud updates now use the same status rules. Switching printers clears the previous printer’s job and AMS data.
- Reduced memory use for MQTT connections, print previews and camera snapshots.
- Fixed USB Wi-Fi setup and missing printer error descriptions.

Choose your display in the [PrintSphere Web Installer](https://cptkirki.github.io/PrintSphere/flash/). Use the OTA image to update an existing device or the initial image for a fresh installation.
