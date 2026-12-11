Raw data, HDR brightness investigation 2026-12-11 20:03-20:13 (android-video). WIP, analysis in progress.
Method: OLED display power proxy = battery charging current (USB input is pinned at ~1.2 A input limit, so
battery current drops 1:1 with extra load). p3_<clip>_<brightness>.txt = uptime, DBV (backlight reg; 0 in the
first 4 files), battery current uA. l3_*_sync.txt = logcat monotonic time of the sampler start + feed start.
Clips (3 s full-screen flat segments): lvl3_sdr = Y 64,940,64,703,64,940,64,530 (BT.709 limited);
lvl3_hdr = Y 64,573,64,640,64,723,64,509 (PQ limited = 0, 203, 0, 420, 0, 1000, 0, 100 nits).
Results (load above neighbouring black, mA):
  user brightness 0.496 (DBV 126): SDR white +140..185, HDR PQ203 +54, PQ420 +112, PQ1000 +116, PQ100 +57
  window brightness 1.0 (DBV 255):  SDR white +820..850, SDR 50%(703) +393, 25%(530) +188;
                                     HDR PQ100 +108, PQ203 +274, PQ420 +463, PQ1000 +686
  SDR white vs slider: 0.25 (DBV 64) +30, 0.496 +107..185, 0.75 (DBV 191) +411, 1.0 +831  -> ~ (DBV/255)^2.4
