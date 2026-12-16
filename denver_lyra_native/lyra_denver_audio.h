#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Service this from the native Lyra event loop before and after display work.
void lyra_denver_audio_poll(void);
void lyra_denver_audio_poll_during_draw(void);
void lyra_denver_audio_poll_during_layout(void);

#ifdef __cplusplus
}
#endif
