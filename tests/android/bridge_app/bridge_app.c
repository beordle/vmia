// The arm64 library of the native bridge's test application (BridgeTest.java).
#include <jni.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int __android_log_print(int priority, const char *tag, const char *format, ...);

// ---- SHA-256 (FIPS 180-4) ----------------------------------------------------------------------------

static uint32_t rotate(uint32_t x, int n) { return x >> n | x << (32 - n); }
static uint32_t constants[64], initial[8];

// The first 32 bits of the fractions of the cube and square roots of the first primes.
static void make_constants(void) {
    int count = 0;
    for (int candidate = 2; count < 64; ++candidate) {
        int prime = 1;
        for (int d = 2; d * d <= candidate; ++d) prime &= candidate % d != 0;
        if (!prime) continue;
        double root = cbrt(candidate);
        constants[count] = (uint32_t)((root - floor(root)) * 4294967296.0);
        root = sqrt(candidate);
        if (count < 8) initial[count] = (uint32_t)((root - floor(root)) * 4294967296.0);
        ++count;
    }
}
static void block(uint32_t state[8], const uint8_t *p) {
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; ++i)
        w[i] = w[i - 16] + w[i - 7] + (rotate(w[i - 15], 7) ^ rotate(w[i - 15], 18) ^ w[i - 15] >> 3) +
               (rotate(w[i - 2], 17) ^ rotate(w[i - 2], 19) ^ w[i - 2] >> 10);
    memcpy(s, state, sizeof(s));
    for (int i = 0; i < 64; ++i) {
        uint32_t a = s[7] + (rotate(s[4], 6) ^ rotate(s[4], 11) ^ rotate(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) +
                     constants[i] + w[i];
        uint32_t b = (rotate(s[0], 2) ^ rotate(s[0], 13) ^ rotate(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        memmove(s + 1, s, 7 * sizeof(s[0]));
        s[4] += a;
        s[0] = a + b;
    }
    for (int i = 0; i < 8; ++i) state[i] += s[i];
}

static jstring sha256(JNIEnv *env, jclass class, jbyteArray array) {
    (void)class;
    jsize size = (*env)->GetArrayLength(env, array);
    jbyte *data = (*env)->GetByteArrayElements(env, array, NULL);
    if (!data) return NULL;
    uint32_t state[8];
    memcpy(state, initial, sizeof(state));
    jsize at = 0;
    for (; at + 64 <= size; at += 64) block(state, (const uint8_t *)data + at);
    uint8_t tail[128] = {0};
    size_t rest = (size_t)(size - at), length = rest < 56 ? 64 : 128;
    memcpy(tail, data + at, rest);
    tail[rest] = 0x80;
    for (int i = 0; i < 8; ++i) tail[length - 1 - (size_t)i] = (uint8_t)((uint64_t)size * 8 >> 8 * i);
    for (size_t i = 0; i < length; i += 64) block(state, tail + i);
    (*env)->ReleaseByteArrayElements(env, array, data, JNI_ABORT);
    char text[65];
    for (int i = 0; i < 8; ++i) snprintf(text + 8 * i, 9, "%08x", state[i]);
    return (*env)->NewStringUTF(env, text);
}

// ---- Calls into Java -----------------------------------------------------------------------------------------

static jlong sum_through_java(JNIEnv *env, jobject self, jintArray array, jstring name, jdouble scale) {
    jmethodID add = (*env)->GetMethodID(env, (*env)->GetObjectClass(env, self), "add", "(IJFDLjava/lang/String;)J");
    if (!add) return -1;
    jint values[16];
    jsize count = (*env)->GetArrayLength(env, array);
    (*env)->GetIntArrayRegion(env, array, 0, count, values);
    jlong last = 0;
    for (jsize i = 0; i < count; ++i)
        last = (*env)->CallLongMethod(env, self, add, i, (jlong)values[i] << 20, 0.5f * (float)i, scale, name);
    return last;
}

static jint nest(JNIEnv *env, jclass class, jint depth) {
    jmethodID down = (*env)->GetStaticMethodID(env, class, "down", "(I)I");
    return down ? (*env)->CallStaticIntMethod(env, class, down, depth) : -1;
}

static jobjectArray objects(JNIEnv *env, jclass class, jstring text, jclass type) {
    (void)class;
    jobjectArray made = (*env)->NewObjectArray(env, 3, (*env)->FindClass(env, "java/lang/Object"), NULL);
    jmethodID construct = (*env)->GetMethodID(env, type, "<init>", "(Ljava/lang/String;)V");
    if (!made || !construct) return NULL;
    jobject builder = (*env)->NewObject(env, type, construct, text);
    jmethodID append = (*env)->GetMethodID(env, type, "append", "(D)Ljava/lang/StringBuilder;");
    (*env)->CallObjectMethod(env, builder, append, 0.125);
    append = (*env)->GetMethodID(env, type, "append", "(C)Ljava/lang/StringBuilder;");
    (*env)->CallObjectMethod(env, builder, append, 0x540d);
    const jchar wide[] = {'w', 0xef, 0x540d};
    (*env)->SetObjectArrayElement(env, made, 0, builder);
    (*env)->SetObjectArrayElement(env, made, 1, (*env)->NewString(env, wide, 3));
    jobject global = (*env)->NewGlobalRef(env, type);
    (*env)->SetObjectArrayElement(env, made, 2, (*env)->AllocObject(env, (*env)->FindClass(env, "java/util/ArrayList")));
    (*env)->DeleteGlobalRef(env, global);
    return made;
}

static jstring catches(JNIEnv *env, jclass class) {
    jmethodID fail = (*env)->GetStaticMethodID(env, class, "fail", "(Ljava/lang/String;)V");
    (*env)->CallStaticVoidMethod(env, class, fail, (*env)->NewStringUTF(env, "thrown by Java"));
    jthrowable error = (*env)->ExceptionOccurred(env);
    if (!error) return NULL;
    (*env)->ExceptionClear(env);
    jmethodID message = (*env)->GetMethodID(env, (*env)->GetObjectClass(env, error), "getMessage", "()Ljava/lang/String;");
    return (*env)->CallObjectMethod(env, error, message);
}

static void throws_state(JNIEnv *env, jclass class, jstring message) {
    (void)class;
    const char *text = (*env)->GetStringUTFChars(env, message, NULL);
    char longer[64];
    snprintf(longer, sizeof(longer), "%s, %d", text, 42);
    (*env)->ReleaseStringUTFChars(env, message, text);
    (*env)->ThrowNew(env, (*env)->FindClass(env, "java/lang/IllegalStateException"), longer);
}

// ---- Values ------------------------------------------------------------------------------------------------------

static jdouble mathematics(JNIEnv *env, jclass class, jdouble value) {
    (void)env, (void)class;
    return sin(value) * exp(value) + pow(value, 1.5) - sqrt(value);
}

static jint direct(JNIEnv *env, jclass class, jobject buffer) {
    (void)class;
    int32_t *words = (*env)->GetDirectBufferAddress(env, buffer);
    if (!words) return -1;
    words[2] = 0x1234567;
    return (jint)(*env)->GetDirectBufferCapacity(env, buffer);
}

static jlong narrow(JNIEnv *env, jclass class, jboolean z, jbyte b, jchar c, jshort s, jint i, jlong j, jfloat f, jdouble d,
                    jboolean z2, jbyte b2, jchar c2, jshort s2, jfloat f2, jfloat f3, jfloat f4, jfloat f5, jfloat f6, jfloat f7,
                    jfloat f8, jdouble d2) {
    (void)env, (void)class;
    int64_t sum = 0;
    const double numbers[] = {z, b, c, s, i, (double)j, f, d, z2, b2, c2, s2, f2, f3, f4, f5, f6, f7, f8, d2};
    for (size_t n = 0; n < sizeof(numbers) / sizeof(numbers[0]); ++n) {
        int64_t bits;
        memcpy(&bits, &numbers[n], sizeof(bits));
        sum = (int64_t)((uint64_t)sum * 31 + (uint64_t)bits);
    }
    return sum;
}

static jstring processor(JNIEnv *env, jclass class) {
    (void)class;
#ifdef __aarch64__
    const char *compiled = "aarch64";
#else
    const char *compiled = "not aarch64";
#endif
    return (*env)->NewStringUTF(env, compiled);
}

static jstring registered(JNIEnv *env, jclass class, jobjectArray numbers, jobjectArray words) {
    (void)class;
    char *text = malloc(256);
    if (!text) return NULL;
    size_t at = 0;
    for (jsize i = 0; i < (*env)->GetArrayLength(env, numbers); ++i)
        at += (size_t)snprintf(text + at, 256 - at, "%d,", (*env)->GetArrayLength(env, (*env)->GetObjectArrayElement(env, numbers, i)));
    for (jsize i = 0; i < (*env)->GetArrayLength(env, words); ++i) {
        jstring word = (*env)->GetObjectArrayElement(env, words, i);
        const char *characters = (*env)->GetStringUTFChars(env, word, NULL);
        at += (size_t)snprintf(text + at, 256 - at, "%s;", characters);
        (*env)->ReleaseStringUTFChars(env, word, characters);
    }
    jstring result = (*env)->NewStringUTF(env, text);
    free(text);
    return result;
}

// Two are found by name, the rest registered.
JNIEXPORT jint JNICALL Java_org_vmia_bridgeapp_BridgeTest_nest(JNIEnv *env, jclass class, jint depth) { return nest(env, class, depth); }
JNIEXPORT jstring JNICALL Java_org_vmia_bridgeapp_BridgeTest_processor(JNIEnv *env, jclass class) { return processor(env, class); }

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)reserved;
    JNIEnv *env = NULL;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
    make_constants();
    static const JNINativeMethod methods[] = {
        {"sha256", "([B)Ljava/lang/String;", (void *)sha256},
        {"sumThroughJava", "([ILjava/lang/String;D)J", (void *)sum_through_java},
        {"objects", "(Ljava/lang/String;Ljava/lang/Class;)[Ljava/lang/Object;", (void *)objects},
        {"mathematics", "(D)D", (void *)mathematics},
        {"direct", "(Ljava/nio/ByteBuffer;)I", (void *)direct},
        {"catches", "()Ljava/lang/String;", (void *)catches},
        {"throwsState", "(Ljava/lang/String;)V", (void *)throws_state},
        {"narrow", "(ZBCSIJFDZBCSFFFFFFFD)J", (void *)narrow},
        {"registered", "([[I[Ljava/lang/String;)Ljava/lang/String;", (void *)registered},
    };
    jclass class = (*env)->FindClass(env, "org/vmia/bridgeapp/BridgeTest");
    if (!class || (*env)->RegisterNatives(env, class, methods, sizeof(methods) / sizeof(methods[0]))) return JNI_ERR;
    __android_log_print(4, "bridgeapp", "JNI_OnLoad on %s", "aarch64");
    return JNI_VERSION_1_6;
}
