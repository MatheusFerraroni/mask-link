# Mask Link

An ESP32-WROOM-32D can join one Wi-Fi network and host another at the same time. Mask Link uses those two interfaces to share an IPv4 connection with nearby devices. A web panel on the ESP32 handles setup, shows connected clients and runs connectivity checks.

The firmware is written in C with ESP-IDF and built with PlatformIO.

```text
Phone or laptop       ESP32                           Upstream network
DHCP client   <-->    SoftAP    <-->    Station   <--> Wi-Fi router
                      DHCP and NAPT     Default route
```

The [Wi-Fi manager](src/wifi_manager.c) keeps the access point available during setup. Once the station receives an IP address, the firmware makes it the default route and enables network address and port translation (NAPT) on the access point. The [ESP-IDF defaults](sdkconfig.defaults) enable IPv4 forwarding and NAPT.

The configuration page is available to devices connected to the ESP32 access point. Its password is fixed in the firmware. The page displays the access point password, so use a trusted test network and keep the panel off untrusted networks.

## First connection

Install PlatformIO and connect the board over USB. The [esp32dev environment](platformio.ini) targets ESP-IDF with a 115200 baud serial monitor.

```sh
pio run
pio run --target upload
pio device monitor --baud 115200
```

1. Join `Masklink` using the factory password `87654321`.
2. Open `http://192.168.4.1` if the captive portal does not appear automatically. The panel is in Portuguese.
3. Under **Rede externa**, scan for a network or enter its SSID manually. Enter the password and save. For an open network, select the corresponding checkbox. Leaving the password blank reuses the saved password for the same SSID.
4. Check that the station has an IP address and that NAT is active. The panel shows signal strength, gateway, DNS, uptime, free heap, device identity and connected clients.

## Reading the connection status

The background connectivity check uses DNS and HTTP, so a network that blocks the HTTP check can appear offline. The manual test reports ping to `8.8.8.8`, DNS resolution and HTTP independently. HTTP expects a 204 response from `connectivitycheck.gstatic.com`; a captive portal, service block or network policy can make that step fail. The event log retains the latest 30 entries in RAM until reboot.

The active-high [status LED](src/status_led.c) uses GPIO 2.

| Pattern | Meaning |
| --- | --- |
| On for 2 seconds, off for 0.3 seconds | Ready for setup |
| Half a second on, half a second off | Joining the upstream network |
| Steady light | Normal operation |
| Two short flashes and a pause | Connectivity check failed |
| One second on, then five short flashes | A client joined the access point |
| Continuous rapid flashes | Saving settings or restarting |
| Rapid flashes for 3 seconds, then two long flashes | Restoring factory settings |
| Three short flashes and a long pause | Error requiring attention |

## Network settings and HTTP interface

Settings persist in [nonvolatile storage](src/storage.c). The default access point serves four clients, advertises DNS `8.8.8.8` and leases addresses from `192.168.4.2` through `192.168.4.50`. The upstream interface uses a locally administered private MAC generated on first startup and retained across reboots.

Changing the access point configuration or upstream MAC restarts the board. Reconnect using the configured SSID or address. The [configuration checks](src/app_config.c) require a nonempty SSID, 1 to 10 clients and an ordered DHCP range in the same `/24` as the access point. The access point address must lie outside that range.

The panel can set an upstream MAC manually, generate a random private MAC, copy the MAC of a connected access point client, or restore the original private MAC. A device's private MAC can vary by network. When reusing a device MAC, disconnect that device from the upstream network to avoid an address conflict.

The [web handlers](src/web_config.c) expose the panel controls.

| Request | Effect |
| --- | --- |
| `GET /` | Open the configuration panel |
| `GET /status` | Read status, clients and events as JSON |
| `GET /scan` | Scan for Wi-Fi networks |
| `POST /save` | Store upstream credentials and connect |
| `POST /forget` | Remove upstream credentials |
| `POST /dns`, `POST /dns/reset` | Set the advertised DNS server or restore its default |
| `POST /sta-mac` | Set, randomize or restore the upstream MAC |
| `POST /ap-config` | Save access point settings and restart |
| `POST /connectivity/test` | Run the manual network checks |
| `POST /reboot` | Restart while retaining settings |
| `POST /factory-reset` | Erase saved credentials and restore access point and DNS defaults |
