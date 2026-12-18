-- WirePlumber 0.4 configuration. The sound card has more than thirty raw PCMs, and every one would become a device in
-- the sound settings. The speaker is a sink of its own in pipewire.conf.d, so the device monitors stay off. These run
-- after the stock files (50-*) have defined the tables, hence the number.
if alsa_monitor then alsa_monitor.enabled = false end
if libcamera_monitor then libcamera_monitor.enabled = false end
if v4l2_monitor then v4l2_monitor.enabled = false end
