/*
 * T9_38_FocusResumeTest.java -- host unit test for the "may I auto-resume?" policy.
 *
 *   javac -d <tmp> src/com/tgz02/voice/FocusResume.java tests/T9_38_FocusResumeTest.java
 *   java -cp <tmp> com.tgz02.voice.FocusResumeTest
 *
 * No Android jar, no device: FocusResume deliberately has no Android types, so the exact
 * class that ships in the ARM APK is the class under test here.
 */
package com.tgz02.voice;

public final class T9_38_FocusResumeTest {

    private static int checks;
    private static int failed;

    private static void check(String what, boolean cond)
    {
        checks++;
        if (!cond) { failed++; System.out.println("FAIL " + what); }
        else System.out.println("ok   " + what);
    }

    private static void eq(String what, int want, int got)
    {
        check(what + " (want " + want + ", got " + got + ")", want == got);
    }

    public static void main(String[] args)
    {
        /* 1. the normal path: playing -> transient loss -> pause + armed -> gain -> one resume */
        {
            FocusResume g = new FocusResume();
            check("1 pause requested on transient loss while playing", g.onLostTransient(true));
            check("1 gate armed after the loss", g.armed());
            check("1 grant resumes", g.onGain(false));
            check("1 gate consumed by the grant", !g.armed());
            check("1 a second grant does nothing (rule 3)", !g.onGain(false));
            eq("1 arms", 1, g.arms());
            eq("1 resumes", 1, g.resumes());
        }

        /* 2. focus loss while already paused arms nothing (rule 1) */
        {
            FocusResume g = new FocusResume();
            check("2 no pause requested when nothing plays", !g.onLostTransient(false));
            check("2 gate stays idle", !g.armed());
            check("2 grant does not resume", !g.onGain(false));
            eq("2 arms", 0, g.arms());
        }

        /* 3. user pause during listening cancels the resume (rule 2) */
        {
            FocusResume g = new FocusResume();
            g.onLostTransient(true);              /* factory took the focus: we paused */
            g.disarm();                            /* user said "暂停" */
            check("3 user pause disarms", !g.armed());
            check("3 grant leaves it paused", !g.onGain(false));
            eq("3 resumes", 0, g.resumes());
        }

        /* 4. track switch while paused for the focus keeps the arming (new track resumes) */
        {
            FocusResume g = new FocusResume();
            g.onLostTransient(true);
            boolean holdForFocus = g.armed();
            if (!holdForFocus) g.disarm();         /* this is exactly what playAt() does */
            check("4 switch holds the new track", holdForFocus);
            check("4 grant starts the NEW track", g.onGain(false));
            eq("4 resumes", 1, g.resumes());
            check("4 and only once", !g.onGain(false));
        }

        /* 5. switch when nothing was armed: no stale arming may survive it (rule 4) */
        {
            FocusResume g = new FocusResume();
            g.onLostTransient(true);
            g.disarm();                            /* switch taken outside the focus pause */
            check("5 switch disarms", !g.armed());
            check("5 grant does nothing", !g.onGain(false));
        }

        /* 6. explicit resume also settles it (rule 5: never start twice) */
        {
            FocusResume g = new FocusResume();
            g.onLostTransient(true);
            g.disarm();                            /* user said "继续" while the factory spoke */
            check("6 explicit resume disarms", !g.armed());
            check("6 later grant is inert", !g.onGain(true));
        }

        /* 7. permanent loss is never resumable (rule 4) */
        {
            FocusResume g = new FocusResume();
            check("7 permanent loss pauses", g.onLostPermanent(true));
            check("7 permanent loss disarms", !g.armed());
            check("7 grant does nothing", !g.onGain(false));
        }

        /* 8. two wakes in a row: still exactly one resume (rule 3) */
        {
            FocusResume g = new FocusResume();
            g.onLostTransient(true);
            g.onLostTransient(false);              /* second loss while paused */
            check("8 second loss keeps one arming", g.armed());
            check("8 first grant resumes", g.onGain(false));
            check("8 second grant does nothing", !g.onGain(false));
            eq("8 resumes", 1, g.resumes());
        }

        /* 9. grant while something is already playing: drop it, do not start again (rule 5) */
        {
            FocusResume g = new FocusResume();
            g.onLostTransient(true);
            check("9 grant with playback running must not resume", !g.onGain(true));
            check("9 arming is dropped", !g.armed());
            eq("9 resumes", 0, g.resumes());
        }

        /* 10. describe() is what the log line shows, so it has to be honest */
        {
            FocusResume g = new FocusResume();
            check("10 idle description", "idle arms=0 resumes=0".equals(g.describe()));
            g.onLostTransient(true);
            check("10 armed description", "armed arms=1 resumes=0".equals(g.describe()));
            g.onGain(false);
            check("10 after resume", "idle arms=1 resumes=1".equals(g.describe()));
        }

        System.out.println();
        System.out.println("checks=" + checks + " failed=" + failed);
        if (failed != 0) System.exit(1);
    }
}
