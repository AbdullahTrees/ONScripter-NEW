package org.umineko_project.onscripter_ru;

import static org.junit.Assert.assertTrue;

import org.junit.Test;

/**
 * The version comparison, which is the part of the update check that is easy to
 * get silently wrong and impossible to notice until a release is already out.
 */
public class UpdateCheckTest {
    private static void older(String left, String right) {
        assertTrue(left + " should be older than " + right,
                UpdateCheck.compareVersions(left, right) < 0);
        assertTrue(right + " should be newer than " + left,
                UpdateCheck.compareVersions(right, left) > 0);
    }

    private static void same(String left, String right) {
        assertTrue(left + " should equal " + right,
                UpdateCheck.compareVersions(left, right) == 0);
    }

    /** The case a string comparison gets wrong: '1' sorts before '9'. */
    @Test
    public void tenIsNewerThanNine() {
        older("1.9", "1.10");
        older("1.9", "1.11");
        older("1.2", "1.10");
    }

    @Test
    public void ordinaryOrdering() {
        older("1.10", "1.11");
        older("1.11", "2.0");
        older("0.9", "1.0");
    }

    @Test
    public void equalVersionsDoNotPrompt() {
        same("1.11", "1.11");
        // A missing part is zero, so these are the same release.
        same("1.11", "1.11.0");
        same("1", "1.0.0");
    }

    /** A tag like 1.11-rc1 must not fail the check outright. */
    @Test
    public void nonNumericPartsAreTolerated() {
        same("1.11-rc1", "1.11");
        older("1.10", "1.11-rc1");
    }
}
