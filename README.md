# Low-Cost IoT-based Weather Station (NILORE)

An advanced, energy-efficient weather monitoring system developed using the **ESP-IDF** framework for the ESP32. This project was designed for the Real-Time Embedded Systems course at PIEAS.

## 🌟 Key Project Features
* **Intelligent Dual-Wake Logic:** * **Timer Wake-up:** Automatically sends data to the cloud every 30 minutes.
    * **Manual Wake-up (GPIO 0):** Pressing the boot button triggers a 2-minute "Active Mode" with a local Access Point.
* **Offline Data Access:** Features a built-in HTTP Web Server. Connect to the `NILORE-WEATHER` WiFi to view real-time data at `http://192.168.4.1`.
* **Hardware Efficiency:** Uses **Deep Sleep** to minimize power consumption, making it ideal for battery-powered deployment.
* **Cloud Integration:** Seamlessly uploads Temperature and Pressure readings to **Adafruit IO**.
* **Persistent Storage:** Uses **NVS (Non-Volatile Storage)** to keep a history of sensor readings and WiFi credentials.

## 🛠️ Hardware Setup
- **MCU:** ESP32
- **Sensor:** BMP280 (I2C) - Temperature & Pressure
- **Display:** SSD1306 OLED (I2C) - Status & Live Data
- **Interface:** Momentary Push Button (GPIO 0)



## 🚀 How to Run
1.  **Configure Credentials:** Edit `main.c` with your WiFi SSID, Password, and Adafruit IO Key.
2.  **Build & Flash:**
    ```cmd
    idf.py build
    idf.py flash
    idf.py monitor
    ```

## 📊 System Logic Flow
1. **Sleep:** ESP32 stays in Deep Sleep (Low Power).
2. **Wake:** Triggered by Timer or Button.
3. **Process:** - Read BMP280 Sensor.
    - If Timer: Connect to WiFi -> Upload to Cloud -> Return to Sleep.
    - If Button: Start OLED -> Start AP & Web Server -> Stay awake 2 mins -> Return to Sleep.



## 👨‍💻 Author
**Muhammad Khuzaifa** Pakistan Institute of Engineering and Applied Sciences (PIEAS)
