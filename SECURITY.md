# Security

## Reporting a problem

Report it privately, through GitHub: on this repository, open **Security → Report a vulnerability**.
Please do not open a public issue for it.

## What the plugin does

The plugin opens no network connection, and takes no input but what its host hands it:
frames to encode and packets to decode.

Its decoder reads packets that arrive from the network, so a malformed packet is its main risk.
The decoder checks every packet's bounds before it reads, and the encoder refuses a frame it cannot bound.
A fault found in the vendored PyroWave is fixed here, and the patch is listed in [vendor/VENDORING.md](vendor/VENDORING.md).

## Supported versions

Before 1.0, only the latest release is supported.
