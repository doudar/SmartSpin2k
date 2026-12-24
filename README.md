<img src="https://raw.githubusercontent.com/doudar/SS2k-Hardware/main/Pictures/ss2k_wiki_banner.png" alt="ss2k banner" height="124">

# You can visit us at [Facebook](https://www.facebook.com/groups/716297469953492/)
# Did you know there's a SmartSpin2k companion App?

Find the source code here! -> [SS2kConfigApp](https://github.com/doudar/SS2kConfigApp/tree/develop) 

You can get it from the Apple App Store here:
<div style="display: flex; flex-wrap: wrap;">
<a href="https://apps.apple.com/us/app/smartspin2k-companion-app/id6477836948?itscg=30200&itsct=apps_box_badge&mttnsubad=6477836948" style="display: inline-block;">
<img src="https://toolbox.marketingtools.apple.com/api/v2/badges/download-on-the-app-store/black/en-us?releaseDate=1711584000" alt="Download on the App Store" style="width: 176px; height: 82px; vertical-align: middle; object-fit: contain;" />
</a>
</div>

Or for Android devices: 
<div style="display: flex; flex-wrap: wrap;">
<a href="https://play.google.com/store/apps/details?id=com.smartspin2k.app">
<img src="https://play.google.com/intl/en_us/badges/static/images/badges/en_badge_web_generic.png" alt="Download on Google Play" style="height: 82px; vertical-align: middle; object-fit: contain;" />
</a>
</div>

# About
SmartSpin2k is a DIY project that allows you to turn any spin bike into a smart trainer. With SmartSpin2k, you can connect your spin bike to Zwift, TrainerRoad, or other popular training apps. This allows you to control your bike's resistance automatically, track your performance, and compete with other riders online.

SmartSpin2k is easy to build and requires only a few simple tools. The [entire build process](https://github.com/doudar/SS2k-Hardware/blob/main/SS2kR3BuildingInstructions.pdf) can be completed in under an hour.

If you are looking for a way to turn your spin bike into a smart trainer, SmartSpin2k is the perfect solution. With its new features and improvements, SmartSpin2k rev 3 is the best version yet.

## Getting Started

To get started with SmartSpin2k, you will need the following:

* A spin bike with a resistance control knob.
* A 3D printer.
* A soldering iron and basic soldering skills.

Once you have these materials, you can follow the [these instructions](https://github.com/doudar/SS2k-Hardware/blob/main/SS2kR3BuildingInstructions.pdf) to build your own SmartSpin2k. If you'd prefer to buy a pre-assembled kit, we have them for sale at [SmartSpin2k.com](https://www.smartspin2k.com/purchase-kits) 

## Pairing the companion app

Open SS2kConfigApp and connect to the trainer. For a new or factory-reset trainer, start with Bluetooth. When the app prompts you, press and hold both shifters together for two seconds. The app can now read settings, configure WiFi and install firmware. Each additional phone or computer pairs separately.

The saved pairing works over Bluetooth and over DirCon on the same WiFi network. It survives reboots and firmware updates. The trainer remembers eight companion apps. Pairing a ninth replaces the app that has gone the longest without connecting. To use that app again, pair it with the shifters. To remove one pairing manually, connect with that app and choose **Forget**. A factory reset clears all pairings and settings. Workout apps can still use standard trainer services such as FTMS without pairing with SS2kConfigApp.

The trainer keeps a log of at least the latest 16 events: pairings added or removed, failed unlocks, changes to WiFi, saved sensors or UDP logging, firmware installs and factory resets. Repeated failed unlocks are grouped. The log holds no names, addresses or ride data, and a factory reset clears it and starts a new one. It stays on the trainer and can only be read over USB with `scripts/read_event_log.py`.

## Features

SmartSpin2k offers a number of features, including:

* Automatic incline resistance control: SmartSpin2k can automatically control your bike's resistance based on the resistance settings in your training app. This allows you to focus on your workout and not worry about adjusting the resistance yourself.
* SmartSpin2k ERG function is a great way to improve your cycling performance. It allows you to train at a consistent power output, which is essential for improving your speed and endurance. ERG stands for "electronic resistance control." It works by automatically adjusting the resistance on your bike based on the power output you set in your training app.
* Online competition: SmartSpin2k can connect to Zwift, TrainerRoad, and many other cycling apps allowing you to compete with other riders online. This is a great way to stay motivated and push yourself to new heights.
* Do you have a spin bike that doesn't output realistic or accurate power numbers? If so, you're not alone. Many spin bikes have inaccurate power meters that can make it difficult to track your progress and train effectively. With SmartSpin2k you can calibrate the power output of your spin bike. 

## Conclusion

SmartSpin2k is a great way to turn any spin bike into a smart trainer. With its new features and improvements, SmartSpin2k Rev 3 is the best version yet. If you are looking for a way to improve your indoor cycling experience, SmartSpin2k is the perfect solution.

### Documentation
Everything you need to know is in the [SS2K Wiki](https://github.com/doudar/SmartSpin2k/wiki)
Hardware files and build assets are in [SS2k-Hardware](https://github.com/doudar/SS2k-Hardware).

## Contributing
1. Install Microsoft Visual Code. https://code.visualstudio.com/
2. Install the **pioarduino IDE** extension (`pioarduino.pioarduino-ide`) recommended by this repository in Visual Studio Code.
3. Install Python https://www.python.org/downloads/
4. Install Pre-commit. https://pre-commit.com `py -m pip install pre-commit`
5. Follow any install warnings to add pre-commit to your path. 
6. Install pre-push git hooks: `pre-commit install --hook-type pre-push`
7. Open this project in the pioarduino IDE.

For command-line builds, use a Python virtual environment and run `python -m pip install -r requirements-ci.txt` from the repository root to install the same pinned pioarduino Core used by CI. CI uses Python 3.11. If that environment already has the upstream `platformio` package installed, uninstall it before installing pioarduino; the two packages share Python modules and command names.

pioarduino still uses `platformio.ini`, the `.platformio` tool directory, and the `pio` / `platformio` commands. Build with `pio run -e release` (classic ESP32) or `pio run -e S3release` (ESP32-S3), and run native tests with `pio test -e native`. See [AGENTS.md](AGENTS.md) for build and validation details.

## Important announcement for existing users
If you experience an issue after upgrading firmware, please follow these instructions in the Wiki. Flashing instructions are available [HERE.](https://github.com/doudar/SmartSpin2k/wiki/Loading-Software)

## Licensing
The hardware designs are licensed under the [CERN Open Hardware License Version 2 - Permissive license](https://github.com/doudar/SS2k-Hardware/blob/main/Hardware/LICENSE).
The software in this project is licensed under the [GNU GENERAL PUBLIC LICENSE Version 2, June 1991 license](LICENSE).

<img src="https://raw.githubusercontent.com/doudar/SS2k-Hardware/main/Pictures/Schwinn_IC4_MOD.png" alt="Hardware 2.0"/> 

[_^^@eMadman's IC4 model_](https://github.com/doudar/SS2k-Hardware/tree/main/Hardware/V2%20-%20Through%20Hole/Direct%20Mount)
