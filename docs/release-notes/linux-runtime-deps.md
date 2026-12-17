## Linux x86_64: runtime packages

`libyse.so` needs glibc 2.39 or newer (Ubuntu 24.04 and later). RtMidi is
linked into it statically. It loads these shared libraries from the system:
PortAudio (`libportaudio.so.2`), libsndfile (`libsndfile.so.1`), ALSA
(`libasound.so.2`) and JACK (`libjack.so.0`). Install them with:

```sh
# Ubuntu 24.04 and 26.04
sudo apt install libportaudio2 libsndfile1 libasound2t64 libjack-jackd2-0

# Fedora
sudo dnf install portaudio libsndfile alsa-lib
```

On Fedora, `portaudio` brings in `libjack.so.0` (from JACK, or PipeWire's
JACK library on a desktop install).
