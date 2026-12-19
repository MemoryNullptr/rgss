#ifndef ANDROID_JNI_H
#define ANDROID_JNI_H

#ifdef __ANDROID__

#include <jni.h>

/* Calling a Java method only works while the calling thread runs on its own
 * stack: ART compares the stack pointer with the bounds of the thread's stack
 * and answers with a StackOverflowError when it is outside them. A Ruby fiber
 * runs on a stack of its own, so a call into Java made from one fails that
 * way, however shallow the fiber is.
 *
 * The exception that stays pending is worse than the failed call: an
 * unrelated call made later returns null and the process aborts ("java_object
 * == null in call to GetObjectClass").
 *
 * So: nothing that runs once per frame calls a Java method (reading a static
 * field does not enter Java, and is fine), and whoever does call into Java
 * drops what may be left pending afterwards. */
namespace AndroidJni {

/* Looks up the activity class. Call it at startup from a thread that Java
 * started, before the RGSS thread exists. */
void init();

/* The activity class, as a global reference. Null before init(), or if the
 * lookup failed. */
jclass activityClass();

/* The JNI environment of the calling thread. */
JNIEnv *env();

/* Clears an exception left pending on the calling thread and says so in the
 * log (the first few times). True if there was one. */
bool dropPendingException(const char *where);

}

#endif /* __ANDROID__ */

#endif /* ANDROID_JNI_H */
