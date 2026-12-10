"""PiNDI web administration.

Two services run this code, both started by pindi-web.py (as are the configuration guard and the network log):
  - the front end (user pindi-web, ports 443/80): TLS, HTTP, pages, uploads. It reads the device's state
    but can't change it, and holds no secrets beyond the TLS key.
  - the broker (--broker, root, no network): sign-in (PAM), sessions and CSRF, and every change to the
    device, asked for over a local socket. A flaw in the exposed front end is then not a root compromise.

Small standard-library HTTPS server (port 443, self-signed or uploaded certificate; port 80 redirects pages):
  - login with the Pi's own user accounts (PAM, members of the sudo group)
  - per display output (detected by the player): enable/disable, NDI stream
    (default OUT_<serial>[_n]), source IP (default any), rotation, mirror, status
  - Inputs tab: detected USB capture devices and HDMI bridges on the camera connectors
    (set up there too, in config.txt), off until enabled
  - network: DHCP or static IP, with automatic rollback unless confirmed
  - Wi-Fi: off by default (hardware switched off in config.txt for a faster boot); on: one network, DHCP
  - change the login password, reboot
  - configuration guard (--guard, and every minute in the broker): verified copies of config.txt, cmdline.txt and
    /etc/default/pindi, put back if the file on the card is damaged or changed by something other than PiNDI
"""
