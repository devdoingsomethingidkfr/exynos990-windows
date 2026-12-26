# r8saudio

The S20 FE's loudspeakers for Windows. Built on Microsoft's SimpleAudioSample
(Windows-driver-samples, audio/simpleaudiosample, MIT license, Copyright (c) Microsoft
Corporation): its WaveRT miniport, topology and KS tables are kept; the stream's position and
buffer are the real ABOX DMA (r8shw.cpp), the capture endpoint is left out.

The hardware sequence (ABOX bypass, Samsung's playback register set, the two CS35L41 amplifiers)
follows Jesvi-iOS's redwood_exynos_sound.c (https://github.com/jesvi-eulah/Jesvi-iOS) and was
first tested on the S20 FE with R8sProbe's "sndtest".
