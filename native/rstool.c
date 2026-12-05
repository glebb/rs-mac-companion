// rstool: command-line front end for rsfile.
//   rstool toc <archive.psarc>...    one line per entry: <start> <end> <length> <path>
//   rstool tones <archive.psarc>...  one JSON line per arrangement in the song index format (song,
//                                     artist, tone slots Base..D, tones, changes [[time, slot id]])
// Build: see build.sh.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rsfile.h"

static void json_string(const char *s) {
    putchar('"');
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') printf("\\%c", c);
        else if (c < 0x20) printf("\\u%04x", c);
        else putchar(c);
    }
    putchar('"');
}

static int ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcmp(s + a - b, suffix);
}

static void toc(rs_psarc *p) {
    for (uint32_t i = 0; i < p->n; i++)
        printf("%llu %llu %llu %s\n", (unsigned long long)p->e[i].offset, (unsigned long long)p->e[i].end,
               (unsigned long long)p->e[i].length, p->e[i].path);
}

// One JSON line per arrangement, the song index format (index_songs.py): arrangement, path,
// song, artist, songKey, persistentId, source, tuning (the stock strings' offsets from E standard, low to high, or
// null; bass: 4 and two more), strings (N, or null), tuningPositional (an RS Extended Range chart's N offsets, each
// from that string's standard pitch, thickest first; only for one), lowString (the lowest string in semitones from
// E2, bass E1, with the cent offset, or null), tuningName ("Drop D", "B standard (7-string)", ..., or null; see
// rs_json_tuning), centOffset, tempo (average BPM, or null), length (seconds, or null), slots (the tone keys of Base
// and A..D, "" if unused, then on to the last of Tone_E..Tone_Z an RS Extended Range chart names), tones [{key, name,
// descriptors, separator, amp, gain (amp gain knob 0-100 or null), gear, rig}], changes [[time, slot id]].
static void tones(rs_psarc *p, const char *archive) {
    for (uint32_t i = 0; i < p->n; i++) {
        const char *path = p->e[i].path;
        if (strncmp(path, "manifests/", 10) || !ends_with(path, ".json")) continue;
        const char *base = strrchr(path, '/') + 1;
        char arr[256], sngpath[512];
        snprintf(arr, sizeof arr, "%.*s", (int)(strlen(base) - 5), base);
        size_t jl = 0;
        char *json = (char *)rs_psarc_read(p, &p->e[i], &jl);
        if (!json) {
            fprintf(stderr, "cannot read %s in %s\n", path, archive);
            continue;
        }
        // Tone_Base, Tone_A..Tone_D, and an RS Extended Range chart's Tone_E..Tone_Z
        char song[512], artist[512], kind[128], song_key[256], pid[128], slots[27][256];
        int nslots = 5;
        rs_json_str(json, "SongName", song, sizeof song);
        rs_json_str(json, "ArtistName", artist, sizeof artist);
        rs_json_str(json, "ArrangementName", kind, sizeof kind);
        rs_json_str(json, "SongKey", song_key, sizeof song_key);
        rs_json_str(json, "PersistentID", pid, sizeof pid);
        for (int s = 0; s < 27; s++) {
            char field[16];
            if (s) snprintf(field, sizeof field, "Tone_%c", 'A' + s - 1);
            else snprintf(field, sizeof field, "Tone_Base");
            if (rs_json_str(json, field, slots[s], sizeof slots[s]) && slots[s][0] && s >= nslots) nslots = s + 1;
        }
        double cents = 0, tempo = -1, length = -1;
        rs_tuning tuning;
        int tuned = rs_json_tuning(json, !strcmp(kind, "Bass"), &tuning);
        rs_json_num(json, "CentOffset", &cents);
        rs_json_num(json, "SongAverageTempo", &tempo);
        rs_json_num(json, "SongLength", &length);
        static rs_tone_def defs[32];
        static char gear[32][512], rig[32][4096];
        int ndefs = rs_json_tones_gear(json, defs, &gear[0][0], sizeof gear[0], &rig[0][0], sizeof rig[0], 32);
        free(json);

        rs_tone_change *ch = NULL;
        int n = 0;
        snprintf(sngpath, sizeof sngpath, "songs/bin/macos/%s.sng", arr);
        const rs_entry *se = rs_psarc_find(p, sngpath);
        if (!se) {  // a Windows archive
            snprintf(sngpath, sizeof sngpath, "songs/bin/generic/%s.sng", arr);
            se = rs_psarc_find(p, sngpath);
        }
        if (se) {
            size_t sl = 0;
            uint8_t *sng = rs_psarc_read(p, se, &sl);
            n = sng ? rs_sng_tones(sng, sl, &ch) : -1;
            free(sng);
            if (n < 0) {
                fprintf(stderr, "cannot read %s in %s\n", sngpath, archive);
                n = 0;
            }
        }
        printf("{\"arrangement\": ");
        json_string(arr);
        printf(", \"path\": ");
        json_string(kind);
        printf(", \"song\": ");
        json_string(song);
        printf(", \"artist\": ");
        json_string(artist);
        printf(", \"songKey\": ");
        json_string(song_key);
        printf(", \"persistentId\": ");
        json_string(pid);
        printf(", \"source\": ");
        json_string(archive);
        printf(", \"tuning\": ");
        if (tuned) {
            const double *t = tuning.stock;
            printf("[%g, %g, %g, %g, %g, %g], \"strings\": %d", t[0], t[1], t[2], t[3], t[4], t[5], tuning.strings);
            if (tuning.extended) {
                printf(", \"tuningPositional\": [");
                for (int s = 0; s < tuning.strings; s++) printf("%s%g", s ? ", " : "", tuning.positional[s]);
                printf("]");
            }
            printf(", \"lowString\": %g, \"tuningName\": ", tuning.low);
            json_string(tuning.name);
        } else {
            printf("null, \"strings\": null, \"lowString\": null, \"tuningName\": null");
        }
        printf(", \"centOffset\": %g, \"tempo\": ", cents);
        if (tempo > 0) printf("%g", tempo);
        else printf("null");
        printf(", \"length\": ");
        if (length > 0) printf("%g", length);
        else printf("null");
        printf(", \"slots\": [");  // Base..D, and on to the last of E..Z the chart names
        for (int s = 0; s < nslots; s++) {
            if (s) printf(", ");
            json_string(slots[s]);
        }
        printf("], \"tones\": [");
        for (int d = 0; d < ndefs; d++) {
            printf("%s{\"key\": ", d ? ", " : "");
            json_string(defs[d].key);
            printf(", \"name\": ");
            json_string(defs[d].name);
            printf(", \"descriptors\": [");
            for (int k = 0; k < defs[d].ndesc; k++) {
                if (k) printf(", ");
                json_string(defs[d].desc[k]);
            }
            printf("], \"separator\": ");
            json_string(defs[d].separator);
            printf(", \"amp\": ");
            json_string(defs[d].amp);
            if (defs[d].gain >= 0) printf(", \"gain\": %.4g", defs[d].gain);
            else printf(", \"gain\": null");
            printf(", \"gear\": [");
            int first = 1;
            for (char *g = gear[d], *end; *g; g = *end ? end + 1 : end) {
                end = strchr(g, ';');
                if (!end) end = g + strlen(g);
                char item[256];
                snprintf(item, sizeof item, "%.*s", (int)(end - g), g);
                printf("%s", first ? "" : ", ");
                json_string(item);
                first = 0;
            }
            printf("], \"rig\": %s}", rig[d]);
        }
        printf("], \"changes\": [");
        for (int c = 0; c < n; c++) printf("%s[%.9g, %d]", c ? ", " : "", ch[c].time, ch[c].id);
        printf("]}\n");
        free(ch);
    }
}

int main(int argc, char **argv) {
    if (argc < 3 || (strcmp(argv[1], "toc") && strcmp(argv[1], "tones"))) {
        fprintf(stderr, "usage: rstool toc|tones <archive.psarc>...\n");
        return 2;
    }
    int failures = 0;
    for (int a = 2; a < argc; a++) {
        rs_psarc *p = rs_psarc_open(argv[a]);
        if (!p) {
            fprintf(stderr, "FAILED %s\n", argv[a]);
            failures++;
            continue;
        }
        if (!strcmp(argv[1], "toc")) toc(p);
        else tones(p, argv[a]);
        rs_psarc_close(p);
    }
    return failures ? 1 : 0;
}
