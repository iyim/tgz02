/*
 * FocusResume.java -- T9-38: the entire policy for "the factory took the audio focus, we
 * paused the music; may we start it again when the factory hands the focus back?".
 *
 * The player pauses for the assistant on purpose (T9-37). The only hard part is deciding
 * whether that pause may be undone automatically. Each rule below is a real regression:
 *
 *  1. Only a transient focus loss that happened WHILE the music was really playing arms a
 *     resume. A loss while already paused arms nothing -- otherwise a pause the user asked
 *     for would be re-armed by the factory's next wake-up. It must not *cancel* an arming
 *     that is still in flight either: a second wake inside the same pause (the factory asks
 *     for focus once per listening session) used to wipe the resume and leave the music
 *     stopped for good.
 *  2. A pause asked for by the user ("暂停", the pause button, a headset key) disarms it.
 *     The factory hands the focus back a moment later; the music still has to stay quiet.
 *  3. It fires at most once. The grant consumes the arming BEFORE the caller resumes, so a
 *     duplicated or late AUDIOFOCUS_GAIN cannot start playback a second time.
 *  4. A track change, stop, playback failure or service destruction disarms it: those
 *     paths decide the playback state themselves, and a later grant must not override them.
 *  5. If something is already playing when the grant arrives, nothing is started and the
 *     arming is dropped (the assistant must never interrupt music it did not pause).
 *
 * Deliberately free of Android types: the same file is compiled into the ARM APK and into
 * the host unit test (t9_07_ui/tests/T9_38_FocusResumeTest.java), so the policy is testable
 * without an emulator or a device.
 */
package com.tgz02.voice;

public final class FocusResume {

    /** true = "we paused for the factory while playing, so we may resume on the grant" */
    private boolean armed;
    /** how many times the state machine armed, for the status/log line */
    private int arms;
    /** how many times a grant was actually converted into a resume */
    private int resumes;

    /** transient focus loss: returns true when the caller has to pause the player */
    public boolean onLostTransient(boolean wasPlaying)
    {
        if (wasPlaying) {                        /* rule 1: arm only when we really paused */
            armed = true;
            arms++;
            return true;
        }
        /* already paused: nothing to pause, and an arming already in flight survives */
        return false;
    }

    /** permanent focus loss (another app took the music): never resumable */
    public boolean onLostPermanent(boolean wasPlaying)
    {
        armed = false;                           /* rule 4 */
        return wasPlaying;
    }

    /** focus handed back: returns true when the caller has to resume the player */
    public boolean onGain(boolean isPlaying)
    {
        boolean want = armed && !isPlaying;      /* rules 3 and 5 */
        armed = false;                           /* consumed even when it does not fire */
        if (want) resumes++;
        return want;
    }

    /** user pause / explicit resume / track change / stop / failure / destroy */
    public void disarm() { armed = false; }

    public boolean armed() { return armed; }

    public int arms() { return arms; }

    public int resumes() { return resumes; }

    /** one line for the log: state=armed|idle arms=N resumes=M */
    public String describe()
    {
        return (armed ? "armed" : "idle") + " arms=" + arms + " resumes=" + resumes;
    }
}
