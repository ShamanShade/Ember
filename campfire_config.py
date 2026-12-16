"""
Where Ember connects. Change these if your server's address changes, then push to GitHub
(the Windows app is rebuilt, and people get the update).

Shared by the chat app (campfire_client.py) and the server window's "Can friends connect?" check.
"""

SERVER_HOST = "campfire-gh0st.duckdns.org"   # DuckDNS name: the server keeps it pointed at your home IP
SERVER_PORT = 55555

# The PS4 server (ps4/README.md). The app tries the PS4 first and falls back to the PC.
PS4_HOST = ""                # the PS4's address on your home network, e.g. "192.168.1.50"; "" = no PS4
PS4_PORT = 55556             # forward this port on your router to the PS4, like 55555 goes to the PC

# The website, hosted on GitHub Pages (published by .github/workflows/pages.yml).
WEB_URL = "https://shamanshade.github.io/Ember/"
# The server's DuckDNS name (e.g. "campfire-shaman"), once https is set up in the server window.
# The website connects there. Empty: the website asks for it (or use WEB_URL?server=NAME).
WEB_SERVER = "campfire-gh0st"
