#pragma once

// Service this from the native Lyra event loop before and after display work.
void lyra_denver_audio_poll();
void lyra_denver_audio_poll_during_draw();
void lyra_denver_audio_poll_during_layout();
