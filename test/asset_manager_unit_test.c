#include <unity.h>
#include <seika/asset/asset_manager.h>
#include <seika/audio/audio.h>
#include <stdio.h>

void setUp(void) {}
void tearDown(void) {}

#if SKA_AUDIO
static const char* WAV_PATH = "asset_manager_unit_test.wav";
#define GROWN_SOURCE_COUNT 48   // past the map's first growth, under SKA_MAX_AUDIO_SOURCES

static void write_u16(FILE* file, uint32 value) {
    fputc(value & 0xFF, file);
    fputc((value >> 8) & 0xFF, file);
}

static void write_u32(FILE* file, uint32 value) {
    write_u16(file, value & 0xFFFF);
    write_u16(file, value >> 16);
}

// 16-bit mono PCM with two silent samples
static void write_test_wav(uint32 sample_rate) {
    FILE* file = fopen(WAV_PATH, "wb");
    TEST_ASSERT_NOT_NULL(file);
    fputs("RIFF", file);
    write_u32(file, 36 + 4);
    fputs("WAVEfmt ", file);
    write_u32(file, 16);
    write_u16(file, 1);
    write_u16(file, 1);
    write_u32(file, sample_rate);
    write_u32(file, sample_rate * 2);
    write_u16(file, 2);
    write_u16(file, 16);
    fputs("data", file);
    write_u32(file, 4);
    write_u32(file, 0);
    fclose(file);
}

// Returned assets stay valid while later loads grow the manager's map
void seika_asset_manager_pointer_survives_growth_test(void) {
    const uint32 sample_rate = 44100;
    write_test_wav(sample_rate);
    ska_audio_set_wav_sample_rate(sample_rate);
    ska_asset_manager_initialize();

    SkaAudioSource* first = ska_asset_manager_try_load_audio_source_wav(WAV_PATH, "key_0");
    TEST_ASSERT_NOT_NULL(first);
    for (int32 i = 1; i < GROWN_SOURCE_COUNT; i++) {
        char key[16];
        snprintf(key, sizeof(key), "key_%d", i);
        TEST_ASSERT_NOT_NULL(ska_asset_manager_try_load_audio_source_wav(WAV_PATH, key));
    }
    TEST_ASSERT_EQUAL_PTR(first, ska_asset_manager_get_audio_source("key_0"));
    TEST_ASSERT_EQUAL_PTR(first, ska_asset_manager_try_load_audio_source_wav(WAV_PATH, "key_0"));
    TEST_ASSERT_TRUE(ska_asset_manager_has_audio_source("key_1"));
    TEST_ASSERT_NULL(ska_asset_manager_get_audio_source("missing"));

    ska_asset_manager_finalize();
    remove(WAV_PATH);
}

// A 44.1 kHz ramp loaded for a 48 kHz device comes out resampled: longer by 48000/44100, same
// shape. The converter's in/out arguments were once swapped, which kept an unwritten buffer.
#define RAMP_FRAMES 441
#define RAMP_STEP 50
void seika_audio_wav_resampled_to_device_rate_test(void) {
    const char* path = "audio_resample_unit_test.wav";
    FILE* file = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(file);
    fputs("RIFF", file);
    write_u32(file, 36 + RAMP_FRAMES * 2);
    fputs("WAVEfmt ", file);
    write_u32(file, 16);
    write_u16(file, 1);
    write_u16(file, 1);
    write_u32(file, 44100);
    write_u32(file, 44100 * 2);
    write_u16(file, 2);
    write_u16(file, 16);
    fputs("data", file);
    write_u32(file, RAMP_FRAMES * 2);
    for (uint32 i = 0; i < RAMP_FRAMES; i++) {
        write_u16(file, i * RAMP_STEP);
    }
    fclose(file);

    const uint32 old_rate = ska_audio_get_wav_sample_rate();
    ska_audio_set_wav_sample_rate(48000);
    SkaAudioSource* source = ska_audio_load_audio_source_wav(path);
    ska_audio_set_wav_sample_rate(old_rate);
    remove(path);

    TEST_ASSERT_NOT_NULL(source);
    TEST_ASSERT_EQUAL_INT(48000, source->sample_rate);
    TEST_ASSERT_EQUAL_INT(1, source->channels);
    TEST_ASSERT_INT_WITHIN(1, RAMP_FRAMES * 48000 / 44100, source->sample_count);
    // Mid-ramp, output frame k sits at input time k * 44100 / 48000 (the low-pass adds a little lag)
    const int16* samples = (const int16*)source->samples;
    for (int32 k = 100; k <= 400; k += 100) {
        const int32 expected = (int32)((f64)k * 44100.0 / 48000.0 * RAMP_STEP);
        TEST_ASSERT_INT_WITHIN(RAMP_STEP * 3, expected, samples[k]);
    }
    ska_audio_delete_audio_source_wav(source);
}
#endif

int main(void) {
    UNITY_BEGIN();
#if SKA_AUDIO
    RUN_TEST(seika_asset_manager_pointer_survives_growth_test);
    RUN_TEST(seika_audio_wav_resampled_to_device_rate_test);
#endif
    return UNITY_END();
}
