/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Siglent oscilloscope backend, for models compatible with communication protocol E02.
 * Based on "Programming Guide EN02E" from https://www.siglenteu.com/download/9103/
 * Should be valid for the following models:
 * 
 * SDS1000CFL                   non-SPO model
 * SDS1000A                     non-SPO model
 * SDS1000CML+/CNL+/DL+/E+/F+   non-SPO model
 * SDS2000/2000X                SPO model
 * SDS1000X/1000X+              SPO model
 * SDS1000X-E/X-C               SPO model       tested
 * SDS2000X-E                   SPO model
 * SDS1000X-U                   SPO model
 * 
 * Implements waveform acquisition over VXI-11 using SCPI commands.
 * Communication principle (same concept as EN11 version):
 * - Explicit single acquisition (TRIG_MODE SINGLE), completion polled with SAST?
 * - Vertical scaling query (C<n>:VOLT_DIV? and C<n>:OFFSET?)
 *   This Siglent FW seems not having a query to retrieve the wavefore parameters
 * - Raw waveform transfer (:WAV:DATA?) by chunks of at most SIGLENT_CHUNK points
 * - Time_base is set in one function only, called both by apply_rate and by
 *   apply_duration, since these cannot be set directly, but will be the result of
 *   setting time_division and minimum sample buffer size.
 * 
 * BUGS:
 * With SDS1104X-E oscilloscope (FW v.6.1.37R10), the SANU? query does not work. It 
 * requires C1 or C3 parameter, despite latest guide states that this has been removed.
 * Note that C2 and C4 does not work, so "SANU? C1" query is used for all channels.
 */

#include "oscilloscope_impl_siglent_e02.h"
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <strings.h>
#include <unistd.h>
#include <locale.h>

// maximum number of points requested in one :WAV:DATA? call
#define SIGLENT_CHUNK 1000000
// 8-bit waveform: 25 codes per vertical division (volts = code*vdiv/25 - offset)
#define SIGLENT_CODE_PER_DIV 25.0

// available buffer sizes (interleaved & not interleaved)
constexpr double MSIZ_avail[]    = {  14e6,  7e6,  1.4e6,  700e3,  140e3,  70e3,  14e3,  7e3 };
constexpr const char* MSIZ_cmd[] = { "14M", "7M", "1.4M", "700K", "140K", "70K", "14K", "7K" };

namespace gr {
namespace oscilloscope {

static double parse_num(const char* s) {
    char buf[64];
    char *p;
    char dp;

    while (*s && ((*s<'0') || (*s>'9')) && (*s!='-') && (*s!='+') && (*s!='.'))
        s++;
    strncpy(buf, s, sizeof(buf)-1);
    buf[sizeof(buf)-1] = '\0';
 
    dp = localeconv()->decimal_point[0];
    p = strchr(buf, '.');
    if (p)
        *p = dp;
    return atof(buf);
}

static void convert_num(char* s) {
    char *p;
    char dp;
   
    dp = localeconv()->decimal_point[0];
    p = strchr(s, dp);
    if (p)
       *p = '.';
}

static int relit(VXI11_CLINK* clink, char* buffer, int buffer_length) {
    memset(buffer, 0, buffer_length);
    int ret = vxi11_receive(clink, buffer, buffer_length-1);
    if (ret > 0)
        buffer[strcspn(buffer, "\r\n")] = '\0';
    return ret;
}

static void envoi(VXI11_CLINK* clink, const char* buffer) {
    vxi11_send(clink, (char*)buffer, (int)strlen(buffer));
}

static int envoi_et_relit(VXI11_CLINK* clink, const char* cmd, char* buffer, size_t buffer_length) {
    memset(buffer, 0, buffer_length);
    int ret = vxi11_send_and_receive(clink, cmd, buffer, buffer_length-1, 100 * VXI11_READ_TIMEOUT);
    if (ret > 0)
        buffer[strcspn(buffer, "\r\n")] = '\0';
    return ret;
}

// sample rate cannot be set directly: it results from timebase and memory depth (:ACQ:SRAT? query only)
// readback current time base and compute the minimum required memory size
static bool set_time_base(VXI11_CLINK* dev, int channels, double duration, double rate) {
    char cmd[256];
    char reply[256];
   
    double MSIZ_min = round(duration * rate);
    int idx = 7 - (channels == 1);
    for (; idx >= 0; idx-=2)
        if (MSIZ_avail[idx] >= MSIZ_min) break;
    if (idx < 0) {
        printf("[siglent] WARNING : rate not reachable, using maximum rate.\n");
        idx += 2;
    }
    sprintf(cmd, "MSIZ %s\n", MSIZ_cmd[idx]);
    envoi(dev, cmd);usleep(20000);
    envoi_et_relit(dev, (const char*)"MSIZ?\n", reply, sizeof(reply));
    if (strncmp(MSIZ_cmd[idx], reply, strlen(MSIZ_cmd[idx])) != 0) {
        printf("[siglent] ERROR : unable to set memory size!\n");
        return false;
    }
    double t_div = MSIZ_avail[idx] / 14.0 / rate;
    sprintf(cmd, "TDIV %e\n", t_div); // 14 horizontal divisions
    convert_num(cmd);
    envoi(dev, cmd);
    // no HREF on Siglent: TDIV is the time of the screen centre relative to the trigger.
    // 7 divisions -> left border of the screen is at the trigger instant (t=0)
    sprintf(cmd, "TDIV?");
    envoi_et_relit(dev, cmd, reply, sizeof(reply));
    t_div = parse_num(reply);
    sprintf(cmd, "TRDL %e\n", -t_div*7.);
    convert_num(cmd);
    envoi(dev, cmd);
    // read back what the scope really does
    memset(reply, 0, sizeof(reply));
    envoi_et_relit(dev, (const char*)"SANU? C1\n", reply, sizeof(reply));   // ---> BUG <---
    double achieved_pts = parse_num(reply);
    printf("[siglent] memory depth for %d points -> %.0f\n", int(rate*duration), achieved_pts);
    envoi_et_relit(dev, (const char*)"SARA?\n", reply, sizeof(reply));
    double achieved_rate = parse_num(reply);
    if (fabs(achieved_rate - rate)/rate > 1.0e-3)
        printf("[siglent] WARNING : unable to set desired sample rate (%e). Achieved -> %e\n", rate, achieved_rate); 
    envoi(dev, "*CLS");usleep(5000); // clear the errors of the rejected candidates
    fflush(stdout);
    return true;
}

bool scope_backend_siglent_e02::init() {
    char* device_name = nullptr;
    char b[256];
   
    _o->dev = nullptr;
    if (vxi11_open_device(&_o->dev, _o->_device_ip, device_name) != 0) {
        printf("[siglent] error opening vxi11\n");
        fflush(stdout);
        return false;
    }
    if (!_o || !_o->dev)
        return false;
    envoi(_o->dev, "*IDN?");
    relit(_o->dev, b, sizeof(b));
    printf("[siglent] IDN: %s\n", b); fflush(stdout);
    envoi(_o->dev, "CHDR OFF\n");usleep(5000);     // no header and no units in responses
    envoi(_o->dev, "*CLS");usleep(5000);
    return true;
}

void scope_backend_siglent_e02::shutdown() {
    if (_o->dev) {
        envoi(_o->dev, "TRMD AUTO\n");
        usleep(5000);
    }
}

bool scope_backend_siglent_e02::apply_range(float range) {
    if (!_o || !_o->dev) return false;
    char cmd[256];
    int c;
    for (c=1;c<=_o->_channels;c++) {
        sprintf(cmd, "C%d:TRACE ON\n", c);               envoi(_o->dev, cmd);
        sprintf(cmd, "C%d:VOLT_DIV %e\n", c, range/8.);  convert_num(cmd);  envoi(_o->dev, cmd); // 8 vertical divisions
        sprintf(cmd, "C%d:OFFSET 0.0\n", c);             envoi(_o->dev, cmd);
    }
    for (;c<=4;c++) {
        sprintf(cmd, "C%d:TRACE OFF\n", c);              envoi(_o->dev, cmd);    
    }
    return true;
}

bool scope_backend_siglent_e02::apply_rate(float rate) {
    if (!_o || !_o->dev)
        return false;
    if (_o->_duration == 0)
        return false; // we need to set duration first
    return set_time_base(_o->dev, _o->_channels, _o->_duration, rate);
}

bool scope_backend_siglent_e02::apply_duration(float dur) {
    if (!_o || !_o->dev)
        return false;
    if (_o->_rate == 0)
        return false; // we need to set rate first
    return set_time_base(_o->dev, _o->_channels, dur, _o->_rate);
}

bool scope_backend_siglent_e02::acquire() {
    if (!_o->dev) return false;
    char buffer[256];
    char cmd[256];
    char reply[256];
    do {
        envoi(_o->dev, "*CLS");usleep(5000);
        envoi(_o->dev, "TRIG_MODE SINGLE");usleep(50000);  // arm single acquisition
        // wait for the end of the acquisition: status goes back to "Stop"
        int tries = 0;
        bool finished = false;
        while (!finished && (tries < 3000)) {
            envoi_et_relit(_o->dev, (const char*)"SAST?", reply, sizeof(reply));
            if (strncasecmp(reply, "Stop", 4) == 0)
                finished = true;
            else
                usleep(10000);
            tries++;
        }
        if (!finished) {
            printf("[siglent] error: acquisition timeout\n");
            fflush(stdout);
            return false;
        }

        for (int chan = 1; chan <= _o->_channels; chan++) {
            // vertical scale and offset, replace the Rigol preamble (yincr/yorg/yref)
            memset(reply, 0, sizeof(reply));
            sprintf(cmd, "C%d:VOLT_DIV?", chan);
            envoi_et_relit(_o->dev, (const char*)cmd, reply, sizeof(reply));
            double vdiv = parse_num(reply);
            memset(reply, 0, sizeof(reply));
            sprintf(cmd, "C%d:OFFSET?", chan);
            envoi_et_relit(_o->dev, (const char*)cmd, reply, sizeof(reply));
            double yorg = parse_num(reply);
            double yincr = vdiv / SIGLENT_CODE_PER_DIV;  // volts per code
            // number of points actually available in memory
            memset(reply, 0, sizeof(reply));
            envoi_et_relit(_o->dev, (const char*)"SANU? C1\n", reply, sizeof(reply));   // ---> BUG <---
            int pts = (int)parse_num(reply);
            int want = _o->_sample_size;  // number of points to read
            if ((pts > 0) && (pts < want)) {
                printf("[siglent] WARNING: %d points returned, %d wanted\n", pts, want);
                fflush(stdout);
                want = pts;
            }

            float* tab = nullptr;
            if (chan == 1) tab = _o->_tab1;
            if (chan == 2) tab = _o->_tab2;
            if (chan == 3) tab = _o->_tab3;
            if (chan == 4) tab = _o->_tab4;

            // read the waveform by chunks
            int done = 0;
            while (done < want) {
                int n = want - done;
                if (n > SIGLENT_CHUNK)
                    n = SIGLENT_CHUNK;
                sprintf(buffer, "WAVEFORM_SETUP NP,%d,FP,%d", n, done);  // 0-based index on Siglent
                envoi(_o->dev, buffer);usleep(5000);
                memset(reply, 0, sizeof(reply));
                sprintf(cmd, "C%d:WF? DAT2", chan);              
                int rcv = envoi_et_relit(_o->dev, cmd, _o->_data_buffer, (n + 256));
                if (strchr(_o->_data_buffer, '#') == NULL) {
                    printf("[siglent] error in trace header\n"); fflush(stdout);
                    return false;
                }
                int off = strchr(_o->_data_buffer, '#') - _o->_data_buffer + 1;
                int nd = _o->_data_buffer[off++] - '0';
                int ln = 0;
                for (int k=0; k<nd; k++, off++) ln=10*ln+(_o->_data_buffer[off]-'0');
                signed char* u = (signed char*)(&_o->_data_buffer[off]); // signed 8-bit codes
                if ((rcv > 0) && (ln > rcv - off)) ln = rcv - off; // truncated transfer: keep what was really received
                if (ln > n) ln = n;
                if (ln <= 0) break;
                if (ln < n) {printf("[siglent] chunk: %d points received, %d requested\n", ln, n);fflush(stdout);}
                if (tab)
                    for (int k = 0; k < ln; k++)
                        tab[done + k] = (float)((double)u[k] * yincr - yorg);
                done += ln;
            }
            if (done != _o->_sample_size) {
                printf("[siglent] chan %d: %d points actually read, %d expected (rest set to 0)\n", chan, done, _o->_sample_size);
                fflush(stdout);
            }
            if (tab)
                for (int k = done; k < _o->_sample_size; k++)
                    tab[k] = 0.0f;
        }
        if ((_o->_tab1[0]==0.) && (_o->_tab1[_o->_sample_size-1]==0.))
            printf("[siglent] wrong measurement: repeat\n");
    } while ((_o->_tab1[0]==0.) && (_o->_tab1[_o->_sample_size-1]==0.));
    return true;
}

} // namespace oscilloscope
} // namespace gr
