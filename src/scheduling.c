/*  Algorythm developped by Fabian Torres & Pierre Hellich
    Semester project Fall 2023
    Adapted by Charlotte Savage and Tim Hillel, 2026, for application to EV driver behaviour
    */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <stdbool.h>
#include "scheduling.h"
#include "utils.h"

/// global _constants
int time_interval;
double speed;
double travel_time_penalty;
int horizon; // total number of time intervals, eg (24*60)/5 = 288
// int num_activities;
int max_num_activities; // max no of activities, to cap search
L_list **bucket;
Activity *activities = NULL;
int DSSR_count;
double total_time;
Label *final_schedule;

// New terms //
double battery_capacity = 60; // capacity in kwh
double soc_full = 1.0;
double soc_threshold = 0.3;           // in %, minimum for comfort
double energy_consumption_rate = 0.2; // kwh_per_km

// Initial SOC parameters for normal distribution
unsigned int seed = 42;            // Default seed for reproducibility (can be changed via set_random_seed())

double initial_soc; // Will be set using normal_random() in create_label()

// Initial SoC is drawn per person on the Python side (SocMixture in
// run_population.py) and pushed down before every run. There is deliberately no
// default value: a silent fallback would mean simulating a population nobody chose.
static int initial_soc_set = 0;
static double initial_soc_value;

static double utility_error_std_dev = 1.0;
static int rng_seeded = 0;

// Utility error terms
// draw them ONCE at the start of each DP() run, store them in arrays, and then
// update_utility() just looks them up.
static double *eps_participation = NULL; 
static double *eps_start_time = NULL;    
static double *eps_duration = NULL;     
static double *eps_travel = NULL;    
static double *eps_charging = NULL; 
static int eps_n = 0;

static void free_utility_error_terms(void)
{
    free(eps_participation);
    free(eps_start_time);
    free(eps_duration);
    free(eps_travel);
    free(eps_charging);
    eps_participation = NULL;
    eps_start_time = NULL;
    eps_duration = NULL;
    eps_travel = NULL;
    eps_charging = NULL;
    eps_n = 0;
}

void draw_utility_error_terms_for_dp(void)
{
    // No noise requested => free any old arrays and exit.
    if (utility_error_std_dev <= 0.0 || max_num_activities <= 0 || activities == NULL)
    {
        free_utility_error_terms();
        return;
    }

    int n = max_num_activities;
    if (eps_n != n)
    {
        free_utility_error_terms();
        eps_participation = (double *)malloc((size_t)n * sizeof(double));
        eps_start_time = (double *)malloc((size_t)n * sizeof(double));
        eps_duration = (double *)malloc((size_t)n * sizeof(double));
        eps_travel = (double *)malloc((size_t)n * (size_t)n * sizeof(double));
        eps_charging = (double *)malloc((size_t)n * 8U * sizeof(double));
        eps_n = n;
    }

    // Draw all the errors we might need.
    for (int i = 0; i < n; i++)
    {
        eps_participation[i] = normal_random(0.0, utility_error_std_dev);
        eps_start_time[i] = normal_random(0.0, utility_error_std_dev);
        eps_duration[i] = normal_random(0.0, utility_error_std_dev);
        for (int mode = 0; mode < 8; mode++)
        {
            eps_charging[i * 8 + mode] = normal_random(0.0, utility_error_std_dev);
        }
    }
    for (int from = 0; from < n; from++)
    {
        for (int to = 0; to < n; to++)
        {
            // Keep travel noise off for self-travel and any travel to/from home (group==0).
            if (from == to || activities[from].group == 0 || activities[to].group == 0)
            {
                eps_travel[from * n + to] = 0.0;
            }
            else
            {
                eps_travel[from * n + to] = normal_random(0.0, utility_error_std_dev);
            }
        }
    }

    // Don’t inject noise into any "home" activities (including dummy dawn/dusk).
    for (int i = 0; i < n; i++)
    {
        if (activities[i].group == 0)
        {
            eps_participation[i] = 0.0;
            eps_start_time[i] = 0.0;
            eps_duration[i] = 0.0;
            for (int mode = 0; mode < 8; mode++)
            {
                eps_charging[i * 8 + mode] = 0.0;
            }
        }
    }
}

double slow_charge_power = 7.0;
double fast_charge_power = 22.0;
double rapid_charge_power = 50.0;

// fraction of battery charged PER TIME INTERVAL
double slow_charge_rate;  // for power 7 kW
double fast_charge_rate;  // for power 22 kW
double rapid_charge_rate; // for power 50 kW

// tariffs
// double home_off_peak_price = 0.07;    // GBP/kWh, https://www.moneysavingexpert.com/utilities/ev-energy-tariffs/
double home_slow_charge_price = 0.26; // GBP/kWh, for a battery of 60 kWh
double ac_charge_price = 0.52;        // GBP/kWh
double public_dc_charge_price = 0.79; // GBP/kWh
// https://www.which.co.uk/reviews/new-and-used-cars/article/electric-car-charging-guide/how-much-does-it-cost-to-charge-an-electric-car-a8f4g1o7JzXj

double tou_peak_factor = 2.5;
double tou_midpeak_factor = 1.5;
double tou_offpeak_factor = 1;

int peak_start = 12;     // 12:00
int peak_end = 18;       // 18:00
int midpeak1_start = 8;  // 8:00
int midpeak1_end = 12;   // 12:00
int midpeak2_start = 18; // 18:00
int midpeak2_end = 21;   // 21:00

int peak_start_interval;
int peak_end_interval;
int midpeak1_start_interval;
int midpeak1_end_interval;
int midpeak2_start_interval;
int midpeak2_end_interval;

/// utility_parameters
double asc_parameters[9];
double early_parameters[9];
double late_parameters[9];
double long_parameters[9];
double short_parameters[9];

// // flex params, if needed
// int flex, mid_flex, not_flex;

// new utility terms
double gamma_charge_work = -3.59;     // inconvenience of charging at work activity
double gamma_charge_non_work = -4.34; // inconvenience of charging at non-work activity
double gamma_charge_home = -3.34;     // inconvenience of charging at home
double theta_soc = -80;               // low battery SOC penalty param
double beta_delta_soc = 25;           // charged battery SOC penalty param
double beta_charge_cost = -0.3;       // param for charging costs per mode

//////////////////////////////////////////////////////////////////////////////////////////////////////////
///////////////////// INITIALISATION /////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////////////////////////////////////

int get_count() { return DSSR_count; }
double get_total_time() { return total_time; }
Label *get_final_schedule() { return final_schedule; }

void initialise_tou_times_intervals(void)
{
    peak_start_interval = (peak_start * 60) / time_interval;
    peak_end_interval = (peak_end * 60) / time_interval;
    midpeak1_start_interval = (midpeak1_start * 60) / time_interval;
    midpeak1_end_interval = (midpeak1_end * 60) / time_interval;
    midpeak2_start_interval = (midpeak2_start * 60) / time_interval;
    midpeak2_end_interval = (midpeak2_end * 60) / time_interval;
}

void initialize_charge_rates(void) // initialise these rates per eqn (39) in paper
// fraction of battery increase PER TIME INTERVAL in hours
{
    double fraction_of_hours_per_interval = time_interval / 60.0;                               // 5 min = 0.0833 hours
    slow_charge_rate = (slow_charge_power / battery_capacity) * fraction_of_hours_per_interval; // fraction of battery charged per time_interval
    fast_charge_rate = (fast_charge_power / battery_capacity) * fraction_of_hours_per_interval;
    rapid_charge_rate = (rapid_charge_power / battery_capacity) * fraction_of_hours_per_interval;
}

void set_random_seed(unsigned int seed_value)
{
    seed = seed_value;
    // Seed immediately so all subsequent random draws (initial SOC, utility error term)
    // are controlled by this seed.
    seed_random(seed_value);
    rng_seeded = 1;
}

void set_fixed_initial_soc(double soc)
{
    initial_soc_set = 1;
    initial_soc_value = soc;

    // Clamp to valid SOC range [0.0, 1.0]
    if (initial_soc_value < 0.0)
        initial_soc_value = 0.0;
    if (initial_soc_value > 1.0)
        initial_soc_value = 1.0;
}

void set_utility_error_std_dev(double std_dev)
{
    if (std_dev < 0.0)
    {
        std_dev = 0.0;
    }
    utility_error_std_dev = std_dev;
}

void set_home_charge_price(double price)
{
    if (price < 0.0)
    {
        price = 0.0;
    }
    home_slow_charge_price = price;
}

void set_ac_charge_price(double price)
{
    if (price < 0.0)
    {
        price = 0.0;
    }
    ac_charge_price = price;
}

void set_public_dc_charge_price(double price)
{
    if (price < 0.0)
    {
        price = 0.0;
    }
    public_dc_charge_price = price;
}

void set_general_parameters(int pyhorizon, double pyspeed, double pytravel_time_penalty, int pytime_interval,
                            double *asc, double *early, double *late, double *longp, double *shortp
                            // int pyflexible, int pymid_flex, int pynot_flex
)
{
    speed = pyspeed;
    travel_time_penalty = pytravel_time_penalty;
    horizon = pyhorizon;
    time_interval = pytime_interval;
    // flex = pyflexible;
    // mid_flex = pymid_flex;
    // not_flex = pynot_flex;
    initialize_charge_rates();
    initialise_tou_times_intervals();

    for (int i = 0; i < 9; i++)
    {
        asc_parameters[i] = asc[i];
        early_parameters[i] = early[i];
        late_parameters[i] = late[i];
        long_parameters[i] = longp[i];
        short_parameters[i] = shortp[i];

    }
};

void set_activities(Activity *activities_data, int pynum_activities)
{
    activities = activities_data;
    max_num_activities = pynum_activities;

    // Normalise base_id. Only dawn (id 0) may legitimately have base_id 0, because
    // duplicate_for_choice never duplicates the dawn/dusk sentinels. So a zero (or
    // out-of-range) base_id on any other row means the caller did not populate the
    // field — most likely a Python ctypes mirror that predates it. Fall back to id
    // rather than silently sending every activity to error-term slot 0.
    for (int i = 0; i < max_num_activities; i++)
    {
        int b = activities[i].base_id;
        if (b < 0 || b >= max_num_activities || (b == 0 && activities[i].id != 0))
        {
            activities[i].base_id = activities[i].id;
        }
    }
}

/* Allocates memory for and initializes a new Label with the specified Activity */
static Label *create_label(Activity *aa)
{
    Label *L = malloc(sizeof(Label));
    L->act_id = 0;
    L->time = aa->min_duration; // double check this, make sure it is in minutes
    L->start_time = 0;
    L->utility = 0;
    L->deviation_start = 0;
    L->deviation_dur = 0;
    L->duration = aa->min_duration;
    L->previous = NULL;
    L->act = aa;
    L->mem = malloc(sizeof(Group_mem));
    L->mem->g = 0;
    L->mem->next = NULL;
    L->mem->previous = NULL;

    // Ensure the RNG is seeded before the utility error draws. main() is shared
    // between the Python drivers (which always call set_random_seed first) and the
    // standalone binary (which never does), so this latch cannot move into main().
    if (!rng_seeded)
    {
        seed_random(seed);
        rng_seeded = 1;
    }

    // Initialize SOC. Aborting is deliberate: there is no sensible default, and a
    // silent one would produce a full run of plausible-looking but unasked-for results.
    if (!initial_soc_set)
    {
        fprintf(stderr, "FATAL: set_fixed_initial_soc() must be called before "
                        "main()/DP(). There is no default initial SoC.\n");
        exit(EXIT_FAILURE);
    }
    initial_soc = initial_soc_value;

    L->soc_at_activity_start = initial_soc; // battery state of charge at the start of activity 𝑎
    L->current_soc = initial_soc;
    L->charge_duration = 0;
    L->delta_soc = 0; // clarify what is meant by this cf (10)
    L->charge_cost_at_activity_start = 0;
    L->current_charge_cost = 0;

    // L->delta_soc_during_interval = 0; // SOC increase during a single time interval, if occurring
    // L->total_delta_soc = 0; // total SOC increase over charging period so far
    // L->soc = initial_soc; // check this - might be parsed from individual data

    return L;
};

//////////////////////////////////////////////////////////////////////////////////////////////////////////
///////////////////// HELPER FUNCTIONS /////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////////////////////////////////////

// ── Travel skim ───────────────────────────────────────────────────────────────
// Optional per-person origin-destination matrices, set from Python via
// set_travel_skim() before each person's DP run. Both are n x n, indexed by
// ACTIVITY id (not location id), so twin rows sharing a location simply carry the
// same values. n is the person's activity count, so these are tiny -- a few KB.
//
// When no skim is set (skim_n == 0) both functions fall back to straight-line
// distance and a single flat speed, which is what the model did before skims
// existed. The validation fixtures rely on that fallback.
static double *skim_distance_m = NULL;   // metres, road distance
static double *skim_time_min = NULL;     // minutes, road travel time
static int skim_n = 0;

void set_travel_skim(double *distance_m, double *time_min, int n)
{
    free(skim_distance_m);
    free(skim_time_min);
    skim_distance_m = NULL;
    skim_time_min = NULL;
    skim_n = 0;

    if (distance_m == NULL || time_min == NULL || n <= 0)
    {
        return; // treated as "no skim" -- callers fall back to Euclidean
    }

    // Copy rather than borrow: the caller's numpy/ctypes buffer may be freed or
    // reused for the next person while the DP is still running.
    size_t cells = (size_t)n * (size_t)n;
    skim_distance_m = (double *)malloc(cells * sizeof(double));
    skim_time_min = (double *)malloc(cells * sizeof(double));
    if (skim_distance_m == NULL || skim_time_min == NULL)
    {
        free(skim_distance_m);
        free(skim_time_min);
        skim_distance_m = NULL;
        skim_time_min = NULL;
        return;
    }
    memcpy(skim_distance_m, distance_m, cells * sizeof(double));
    memcpy(skim_time_min, time_min, cells * sizeof(double));
    skim_n = n;
}

void clear_travel_skim(void)
{
    set_travel_skim(NULL, NULL, 0);
}

static double distance_x(Activity *a1, Activity *a2)
{
    // Distance in metres. Road distance from the skim when one is loaded,
    // otherwise straight-line between the coordinates.
    if (skim_n > 0 && a1->id >= 0 && a1->id < skim_n && a2->id >= 0 && a2->id < skim_n)
    {
        return skim_distance_m[(size_t)a1->id * (size_t)skim_n + (size_t)a2->id];
    }
    double dx = (double)(a2->x - a1->x);
    double dy = (double)(a2->y - a1->y);
    double dist = sqrt(dx * dx + dy * dy);
    return dist;
};

static int travel_time(Activity *a1, Activity *a2) // returns travel time in no of intervals
{
    double minutes;
    if (skim_n > 0 && a1->id >= 0 && a1->id < skim_n && a2->id >= 0 && a2->id < skim_n)
    {
        // Road travel time, which is NOT distance/speed: a motorway leg and an
        // urban leg of the same length take different times.
        minutes = skim_time_min[(size_t)a1->id * (size_t)skim_n + (size_t)a2->id];
    }
    else
    {
        double dist = distance_x(a1, a2);
        minutes = dist / speed; // speed is metres per minute
    }
    int intervals = (int)ceil(minutes / (double)time_interval);
    if (intervals < 0)
    {
        intervals = 0;
    }
    return intervals;
};

static double energy_consumed_soc(Activity *a1, Activity *a2) // energy consumed in SOC going from one activity to another
{
    double distance_km = distance_x(a1, a2) / 1000;
    double energy_kWh = energy_consumption_rate * distance_km;

    // convert to a percent of the battery capacity (ie represent in SOC)
    double soc_consumed = energy_kWh / battery_capacity;

    return soc_consumed;
};

static void get_charge_rate_and_price(Activity *a, double result[2])
// need to make sure activity charge modes are parsed to ints for this to work
// all charge rates are in % terms of battery capacity, not absolute terms
{
    double charge_rate = 0.0;
    double charge_price = 0.0;

    switch (a->charge_mode)
    {
    case 0: // not charging
        charge_rate = 0;
        charge_price = 0;
        break;

    case 1: // public slow charging (7 kW post)
        // Billed at the public AC tariff WHEREVER it occurs, including a public post
        // within walking distance of the home. Private home chargers are mode 7, so
        // this no longer has to infer the tariff from the activity group -- which was
        // wrong for the 22,490 non-home 7 kW rows that used to bill at the domestic
        // rate, and would have been wrong again for public posts near the home once
        // home_charging_share drops below 1.
        charge_rate = slow_charge_rate;
        charge_price = ac_charge_price;
        break;

    case 2: // fast charging
        charge_rate = fast_charge_rate;
        charge_price = ac_charge_price;
        break;

    case 3: // rapid charging
        charge_rate = rapid_charge_rate;
        charge_price = public_dc_charge_price;
        break;

    case 4: // free slow charging
        charge_rate = slow_charge_rate;
        charge_price = 0.0;
        break;

    case 5: // free fast charging
        charge_rate = fast_charge_rate;
        charge_price = 0.0;
        break;

    case 6: // free rapid charging
        charge_rate = rapid_charge_rate;
        charge_price = 0.0;
        break;

    case 7: // PRIVATE home slow charging (7 kW), billed at the domestic tariff.
        // Set by HOME_CHARGE_MODE in prepare_sheffield_data.py, and only for persons
        // whose has_home_charger flag is set. Distinct from mode 1 so that "I own a
        // charger" and "there is a public post down the street" are separable in the
        // data rather than sharing one number.
        charge_rate = slow_charge_rate;
        charge_price = home_slow_charge_price;
        break;
    }
    result[0] = charge_rate;
    result[1] = charge_price;
}

static double get_tou_factor(int time)
{
    // double hour = (time * time_interval) / 60; // gives the time in 24hour standard

    if (time >= peak_start_interval && time < peak_end_interval)
    {
        return tou_peak_factor;
    }
    else if ((time >= midpeak1_start_interval && time < midpeak1_end_interval) || (time >= midpeak2_start_interval && time < midpeak2_end_interval))
    {
        return tou_midpeak_factor;
    }
    else
    {
        return tou_offpeak_factor;
    }
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////// BIG FUNCTIONS ////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////////////////////////////////////

/*  Determines if an Activity a can be added to a sequence ending in label L.
    It returns 1 if it's feasible and 0 if it's not.
    Note - a is the considered activity, but does not yet have fixed duration
    or charging participation.
    As such, most constraints apply to the considered activity, a, except for
    duration and charging-based constraints which must be applied to L
    */

static int is_feasible(Label *L, Activity *a)
{
    // need to check charging stuff here
    // charge time - for new function for activity transition,

    // update_SOC to cap the charging time min(act_duration, time to full)
    // need to check the SOC can't go negative

    if (L == NULL)
    { // if no Label, 'a' cannot be added
        return 0;
    }
    if (L->act_id != 0 && a->id == 0)
    { // exclude dawn if it's not the 1st activity of the label
        return 0;
    }

    // CASE 1: Continuing at SAME activity
    if (L->act_id == a->id)
    { // If the current activity in L is the same as a, check the duration
        if (L->duration + 1 > a->max_duration)
        { // max duration
            return 0;
        }
        // if it is the same activity, you need the same charging state as the previous one
        if (a->is_charging)
        {
            // constraint 35
            if (a->charge_mode == 0)
            {
                return 0;
            }

            // if (L->previous != NULL && L->act->charge_mode != a->charge_mode)
            // {
            //     return 0;
            // } // check continuity of charge mode, only from second activity

            // check constraint 26:
            double results[2];
            get_charge_rate_and_price(a, results);
            double charge_rate = results[0]; // this is the change in SOC for the time interval
            // double charge_price = results[1];

            // double delta_soc = charge_rate * time_interval / 60;
            // Allow continuing the activity even if the battery is full (or would overfill).
            // Charging itself is capped in update_label_from_activity() using fmin() and
            // is disabled when current_soc >= soc_full, so feasibility should not block
            // staying at the activity after reaching full SOC.

            // if (L->charge_duration <= 0)
            // {
            //     return 0;
            // } //constraint 31, do NOT need this here because we only check on activity a
        }

        if (a->is_service_station) // always have to be charging at a service station
        {
            if (!a->is_charging)
            {
                return 0;
            }
        }
        return 1;
    }

    // Case 2: different activity from before

    if (L->act_id != a->id)
    // when act changes, constraints are checked AND utility gets updated
    { // If act of L isn't the same as a, do some checks
        if (L->previous != NULL && L->previous->act_id == a->id)
        { // is the previous activity the same as a ? pas sur de l'interet
            return 0;
        }
        if (L->act_id == max_num_activities - 1)
        { // Ensuring the current activity isn't the last one
            return 0;
        }
        if (L->duration < L->act->min_duration)
        { // Verifying the user has remained for minimum duration of the current activity
            return 0;
        }

        int tt = travel_time(L->act, a);
        // current time + travel_time for a + min duration for a + time for returning home > end of horizon
        // Ie enough time left in the horizon to add this activity
        if (L->time + tt + a->min_duration +
                travel_time(a, &activities[max_num_activities - 1]) >=
            horizon - 1)
        {
            return 0;
        }
        // Making sure the new activity starts and ends within its allowed time window : signes changed !
        if (L->time + tt < a->earliest_start)
        {
            return 0;
        }
        // if current time + travel time to next activity is less than the latest possible start time of the next activity,
        // not allowed
        if (L->time + tt > a->latest_start)
        {
            return 0;
        }
        // if we have already done this particular activity
        if (mem_contains(L, a))
        {
            // printf("\n mem_contains = %d", mem_contains(L,a));
            return 0;
        }

        // SOC constraint: must be non-negative after travel
        double soc_after_travel = L->current_soc - energy_consumed_soc(L->act, a);
        if (soc_after_travel < 0)
        {
            return 0;
        }

        // constraint 35
        if (a->is_charging && a->charge_mode == 0)
        {
            return 0;
        }
        // if (a->is_charging)
        // {
        //     double results[2];
        //     get_charge_rate_and_price(a, results);
        //     double charge_rate = results[0];
        //     // double charge_price = results[1];

        //     // double delta_soc = charge_rate * time_interval / 60;

        //     if (soc_after_travel + charge_rate > soc_full)
        //     {
        //         return 0;
        //     } // constraint 26, but makes sure we don't pick an overzealous charge mode
        // }

        if (a->is_service_station)

        {
            if (!a->is_charging) // constraint 33
            {
                return 0;
            }
        }
        return 1;
    }
    return 0; // unreachable: the two cases above cover every label, stops warning
};

// function to fix all the variables
// and check the constraints at the end of an activity

/*  checks if Label L1 dominates Label L2 based on certain criteria.
    This aims to maximise the utility function

    Without pruning, the number of labels explodes exponentially
    Dominance identifies labels that are strictly worse than others and can be safely discarded
    This is the key to computational efficiency

    0 = no dominance
    1 = L1 dominates by default because L2 is NULL
    2 = L1 dominates L2 based on the criteria */

// Defined further down, next to the timing-units flag it reads.
static double deviation_in_coefficient_units(double intervals);

/*  The short/long penalty an activity owes for a stay of `duration` intervals.
    Zero for home/dawn/dusk (group 0) and service stations, which are exempt. */
static double duration_penalty(Activity *a, int duration)
{
    if (a->group == 0 || a->is_service_station)
    {
        return 0.0;
    }
    return short_parameters[a->group] *
               deviation_in_coefficient_units(fmax(0, a->des_duration - duration)) +
           long_parameters[a->group] *
               deviation_in_coefficient_units(fmax(0, duration - a->des_duration));
}

/*  The most that a label sitting at `a` with duration d2 could still gain over one
    with duration d1, counting only the duration penalty they have yet to pay.

    Both labels are at the same activity at the same time, so if they each stay k
    more intervals they exit owing P(d1+k) and P(d2+k). For L1 to dominate we need
    its utility lead to cover the largest value of P(d2+k) - P(d1+k) over every k.

    P is piecewise linear with a single kink at des_duration, so that maximum is
    attained at k = 0, at whichever kink is still ahead, or at the longest stay the
    activity permits. Evaluating those points is exact, not a bound.

    This is what makes dominance safe on duration. The penalty is not paid until a
    label LEAVES, so two labels in the same (time, activity) cell carry different
    unpaid debts that `utility` does not show; comparing on utility alone discarded
    labels that would have finished better. */
/*  SoC granularity for dominance, as a number of buckets over [0, 1].

    SoC is a continuous resource. Comparing it exactly (`L1->soc >= L2->soc`) is
    correct but almost never true, so dominance stops firing, label lists grow
    without bound and both time and memory explode: measured at 24 s and 2.25 GB
    for a single heavy person, against 32 ms under the old rule.

    Rounding to buckets restores pruning. The cost is a bounded approximation:
    a label can dominate one with at most 1/soc_dominance_buckets more charge, so
    the theta_soc term can be wrong by at most |theta_soc| / buckets per activity.
      0   = exact comparison (correct, unaffordable)
      200 = 0.5% buckets, worst-case 0.40 utils per activity
      1000 = 0.1% buckets, worst-case 0.08 utils per activity
    Set to -1 to ignore SoC entirely, which is what the model did originally. */
int soc_dominance_buckets = -1;

void set_soc_dominance_buckets(int buckets)
{
    soc_dominance_buckets = buckets;
}

static int soc_allows_dominance(Label *L1, Label *L2)
{
    if (soc_dominance_buckets < 0)
    {
        return 1; // SoC ignored (legacy behaviour)
    }
    if (soc_dominance_buckets == 0)
    {
        return L1->current_soc >= L2->current_soc; // exact
    }
    double b = (double)soc_dominance_buckets;
    return floor(L1->current_soc * b) >= floor(L2->current_soc * b);
}

int exact_duration_dominance = 0;

void set_exact_duration_dominance(int on)
{
    exact_duration_dominance = on ? 1 : 0;
}

static double max_future_duration_advantage(Activity *a, int d1, int d2)
{
    /*  Off by default. The condition is exact, but it makes dominance fire so
        rarely that label lists explode: measured at 1102 ms/person against
        7 ms with it off -- 157x, or ~19.5 h for the full population at 2 workers.
        With it off the DP is fast but knowingly slightly suboptimal (the
        optimality fixtures miss by 0.28 and 0.19 utils).

        Turn it on via set_exact_duration_dominance(1) for validation runs and for
        any result that has to be provably optimal. */
    if (!exact_duration_dominance || d1 == d2 || a->group == 0 ||
        a->is_service_station)
    {
        return 0.0;
    }

    int candidates[4];
    int n = 0;
    candidates[n++] = 0;
    if (a->des_duration > d1)
    {
        candidates[n++] = a->des_duration - d1;
    }
    if (a->des_duration > d2)
    {
        candidates[n++] = a->des_duration - d2;
    }
    candidates[n++] = a->max_duration;

    double best = -INFINITY;
    for (int i = 0; i < n; i++)
    {
        int k = candidates[i];
        double g = duration_penalty(a, d2 + k) - duration_penalty(a, d1 + k);
        if (g > best)
        {
            best = g;
        }
    }
    return best;
}

static int dominates(Label *L1, Label *L2)
{
    if (L1 == NULL)
    {
        return 0;
    }
    if (L2 == NULL)
    {
        return 1;
    }
    if (L1->act_id != L2->act_id)
    {
        return 0;
    }

    if (L1->utility >= L2->utility)
    { // L1 a une meilleure utility que L2

        // if(L1->time <= L2->time){
        //     return 2;
        // }

        /*  S'assure que tous les group de L2 sont dans L1, sinon ca veut dire que L2 peut etre moins bien pcq elle nn'a pas encore fait un group.
            Au contraire si L1 est meilleur alors que il n'a meme pas fait tous les groupes de L2, ca veut dire que son choice set est tjrs plus grand */
        // Dominance should keep the label with the larger future choice set:
        // if L1 has visited a subset of L2's groups, L1 can emulate any continuation of L2.
        if (dom_mem_contains(L1, L2))
        {

            /*  Dominance must hold on every resource that constrains the future,
                not just on utility. Battery is one of them: a label with more
                utility but less charge may be unable to make a drive the other
                could, and pays a larger theta_soc penalty at every subsequent
                activity. Comparing on utility alone discarded such labels.

                (The time test is vacuous -- the bucket cell is keyed by time, so
                every label in it has the same time -- but it is kept for clarity
                about what the dominance conditions are.) */
            if (L1->time <= L2->time && soc_allows_dominance(L1, L2) &&
                (L1->utility - L2->utility) >=
                    max_future_duration_advantage(L1->act, L1->duration, L2->duration))
            {
                return 2;
            }

            // // Exact method v1
            // if(L1->duration == L2->duration){return 2;}
            // // if(L1->utility - duration_Ut[L1->acity][L1->duration] <= L2->utility - duration_Ut[L2->acity][L2->duration]){
            // int group = L1->act->group;
            // int des_dur = L1->act->des_duration;
            // if(
            //     L1->utility
            //     + short_parameters[group] * time_interval * fmax(0, des_dur - L1->duration - 2)
            //     + long_parameters[group] * time_interval * fmax(0, L1->duration - des_dur - 2)
            //     <=
            //     L2->utility
            //     + short_parameters[group] * time_interval * fmax(0, des_dur - L2->duration - 2)
            //     + long_parameters[group] * time_interval * fmax(0, L2->duration - des_dur - 2) ){
            //     return 2;
            // }
        }
    }
    return 0;
};

/*  Units for the timing/duration penalty coefficients.

    early/late/long/short are transcribed from Wang et al. (2025) Table A.1, which
    inherits the OASIS specification (Pougala et al.). Neither paper states whether
    the deviation term is in hours or minutes, and it matters by a factor of 60.

    The evidence points to hours: the estimated ASCs run 1.9-17.4, which is the
    natural scale for a logit whose error term has sd ~1.28, and an hour's deviation
    priced in minutes would be hundreds of utils -- large enough to make choice
    deterministic and the model unestimable. Billing per minute also made being
    15 minutes early to work (-20.6) cost twice what working was worth (+10.6).

    Set to 0 to restore the previous per-minute behaviour for a sensitivity run.
    UNRESOLVED: confirm with the authors before treating either as settled. */
int timing_coefficients_per_hour = 1;

/*  Converts a deviation expressed in time intervals into the units the timing
    coefficients are quoted in. */
static double deviation_in_coefficient_units(double intervals)
{
    if (timing_coefficients_per_hour)
    {
        return intervals * (double)time_interval / 60.0; // hours
    }
    return intervals * (double)time_interval; // minutes (legacy)
}

void set_timing_coefficients_per_hour(int per_hour)
{
    timing_coefficients_per_hour = per_hour ? 1 : 0;
}

/* Calculate the utility of a label based on its starting activity and the duration of the one that just finished */
static double update_utility(Label *L)
// make sure to check that you start a new activity in label_update before this is calculated
// function on the basis of minutes
// time horizons differences are multiplied to be expressed in minutes from the parameters

// check if charging constrants can be used to deal with service stations instead
// time window constraints between 7am and 11pm, not allowed outside that
{
    // should have an error term, but don't need a cost penalty
    // cost of travel is associated with EV cost only, don't account for EV tax, parking etc
    // to be listed as assumptions at beginning of paper

    int activity_type = L->act->group;
    Activity *act = L->act;

    Label *previous_L = L->previous;
    Activity *previous_act = previous_L->act;
    int previous_activity_type = previous_act->group;

    L->utility = previous_L->utility;

    L->utility += asc_parameters[activity_type];
    L->utility += travel_time_penalty * travel_time(previous_act, act);

    // Error terms (drawn once per DP run). If std dev is 0, these arrays are NULL and add 0.
    // Keyed on base_id, not id: charge/no-charge twins describe the same activity
    // and the same physical trip, so they must share these draws. Keying on id
    // would give a duplicated row a second independent draw, inflating how often
    // it is chosen (E[max(e1,e2)] > E[e]).
    if (eps_participation != NULL)
    {
        L->utility += eps_participation[act->base_id];
        L->utility += eps_travel[previous_act->base_id * eps_n + act->base_id];
    }

    // service station has no duration penalties - its only penalties come from cost of charge
    // so only apply these below to non-home and non service station activities

    // PENALTY FOR FINISHING PREVIOUS ACTIVITY (duration deviation)
    if (previous_activity_type != 0 && !previous_act->is_service_station)
    {
        L->utility += short_parameters[previous_activity_type] *
                      deviation_in_coefficient_units(
                          fmax(0, previous_act->des_duration - previous_L->duration));
        L->utility += long_parameters[previous_activity_type] *
                      deviation_in_coefficient_units(
                          fmax(0, previous_L->duration - previous_act->des_duration));
        if (eps_duration != NULL)
        {
            L->utility += eps_duration[previous_act->base_id];
        }
    }

    // Early/late start penalty (timing deviation)
    if (activity_type != 0 && !act->is_service_station)
    {
        L->utility += early_parameters[activity_type] *
                      deviation_in_coefficient_units(
                          fmax(0, act->des_start_time - L->start_time));
        L->utility += late_parameters[activity_type] *
                      deviation_in_coefficient_units(
                          fmax(0, L->start_time - act->des_start_time));
        if (eps_start_time != NULL)
        {
            L->utility += eps_start_time[act->base_id];
        }
    }

    // SOC anxiety/disutility at activity start (paper Eq. 8 uses SOC_a).
    // Apply at the start of each non-dummy activity so SOC influences subsequent choices.
    // (Dawn/dusk are dummy home activities; keep their utility at 0.)
    if (act->id != 0 && act->id != max_num_activities - 1)
    {
        L->utility += theta_soc * fmax(0, soc_threshold - L->soc_at_activity_start);
    }

    // calculate the utility change from charging at finished activity
    if (previous_act->is_charging)
    {
        if (previous_activity_type == 1)
        {
            L->utility += gamma_charge_work;
        }
        else if (previous_activity_type == 0)
        {
            L->utility += gamma_charge_home;
        }
        else
        {
            L->utility += gamma_charge_non_work;
        }

        double total_delta_soc = previous_L->current_soc - previous_L->soc_at_activity_start;
        L->utility += beta_delta_soc * total_delta_soc;
        if (previous_L->previous != NULL) // if the previous act is not empty (ie it is after dawn), need to calc the charge cost
        // if (previous_L->charge_cost_at_activity_start > 0)
        {
            double activity_charge_cost = previous_L->current_charge_cost - previous_L->charge_cost_at_activity_start;
            L->utility += beta_charge_cost * activity_charge_cost;
        }
        else
        {
            L->utility += beta_charge_cost * previous_L->current_charge_cost;
        }

        // Charging-specific error term (drawn once per DP run). This one stays keyed
        // on id, not base_id: it is the noise on the charging decision itself, which
        // is exactly what should differ between a row and its no-charge twin.
        if (eps_charging != NULL)
        {
            int mode = previous_act->charge_mode;
            if (mode < 0)
                mode = 0;
            if (mode > 7)
                mode = 7;
            L->utility += eps_charging[previous_act->id * 8 + mode];
        }
    }

    return L->utility;
};

// only go to update utility if it is a new act
// SOC is updated in update_label
// if charging, calculate the remaining uncharged amount, working in 5 min interval
// calc remaining spare capacity, if it is >0 then charge until full
// max amount of charge possible in that interval

// /*  Generates a new label L based on an existing label current_label and an activity a */
static Label *update_label_from_activity(Label *current_label, Activity *a)
// This function updates labels by one time interval (5 mins)
//   1. Check if new activity first
//   2. If new: transition to new activity (update utility, advance timestamp, reduce SOC)
//   3. If not new: do simple time update
//   4. Update charging regardless of new or not
{
    Label *new_label = malloc(sizeof(Label));
    new_label->previous = current_label;
    new_label->act = a;
    new_label->act_id = a->id;
    new_label->deviation_start = current_label->deviation_start;
    new_label->deviation_dur = current_label->deviation_dur;
    new_label->current_charge_cost = current_label->current_charge_cost; // inherit cumulative charging cost

    // STEP 1: Check if new activity
    if (a->id != current_label->act_id)
    {
        // Transition to new activity:
        // - Calculate start time (current time + travel time)
        // - Update memory
        // - Reduce SOC for travel
        // - Initialize time and duration

        new_label->start_time = current_label->time + travel_time(current_label->act, a);
        new_label->mem = unionLinkedLists(current_label->mem, a->memory, a->group);

        //  below to be by interval, maybe adapt across min_duration in future
        if (a->id == max_num_activities - 1)
        {                                                              // d'ou le saut chelou a la fin : DUSK (pas de utility pour dusk)
            new_label->duration = horizon - new_label->start_time - 1; // set to 0 before
            new_label->time = horizon - 1;                             // pq pas le temps actuel (pour uen 3e var de starting time)
        }
        else
        {
            new_label->duration = 1;
            new_label->time = new_label->start_time + new_label->duration;
        }

        // Reduce SOC by travel consumption
        double soc_consumed = energy_consumed_soc(current_label->act, a);
        new_label->soc_at_activity_start = current_label->current_soc - soc_consumed;
        new_label->current_soc = new_label->soc_at_activity_start; // initialise the soc in case of charging

        // Initialize charging variables for new activity
        new_label->charge_duration = 0;
        new_label->delta_soc = 0;
        new_label->charge_cost_at_activity_start = current_label->current_charge_cost;
        // STEP 1b: Calculate charging for first interval of new activity (if charging)
        //  This must happen before calling update_utility so that utility calculation has access to charging data
        //  need to adapt this to deal with the situation where
        //  charging will be completed BEFORE activity is over
        //  - so there will be time spent idle at the charger
        if (a->is_charging)
        {
            double results[2];
            get_charge_rate_and_price(a, results);
            double charge_rate = results[0];
            double charge_price = results[1];
            // double max_possible_charge = charge_rate * (time_interval / 60.0);
            new_label->delta_soc = fmin(soc_full - new_label->current_soc, charge_rate);
            new_label->current_soc += new_label->delta_soc;
            new_label->charge_duration = 1;

            // Calculate charging cost for this first interval
            double tou_factor = get_tou_factor(new_label->start_time);
            double energy_charged_kwh = new_label->delta_soc * battery_capacity;
            double interval_cost = charge_price * tou_factor * energy_charged_kwh;
            new_label->current_charge_cost += interval_cost;
        }

        // Update utility ONLY when moving to new activity
        new_label->utility = update_utility(new_label);

        // Calculate deviation penalties for activity transitions
        // **SERVICE STATION HANDLING**: No deviation penalties
        if (!a->is_service_station && a->group != 0)
        {
            new_label->deviation_start += abs(new_label->start_time - a->des_start_time);
        }

        if (!current_label->act->is_service_station && current_label->act->group != 0)
        {
            new_label->deviation_dur += abs(current_label->duration - current_label->act->des_duration);
        }
    }
    else // SAME ACTIVITY - simple time update
    {
        // Continue at same activity - just advance by one time interval
        new_label->start_time = current_label->start_time;
        new_label->time = current_label->time + 1; // advance by 1 time interval
        new_label->duration = current_label->duration + 1;
        new_label->mem = copyLinkedList(current_label->mem);

        // Inherit SOC and charging cost (will be updated below if charging)
        // no decrease in SOC possible because no travel involved
        new_label->current_soc = current_label->current_soc;
        new_label->soc_at_activity_start = current_label->soc_at_activity_start;
        new_label->charge_duration = current_label->charge_duration;
        new_label->delta_soc = 0;                                                                // change in charging per interval
        new_label->charge_cost_at_activity_start = current_label->charge_cost_at_activity_start; // inherit this state

        // Utility stays the same - no update for continuing activity
        new_label->utility = current_label->utility;

        // STEP 2: Update charging for continuing activity
        // Only update SOC and costs here - NO utility changes
        if (a->is_charging && (new_label->current_soc < soc_full || a->is_service_station))
        {
            new_label->charge_duration += 1;

            double results[2];
            get_charge_rate_and_price(a, results);
            double charge_rate = results[0];
            double charge_price = results[1];

            // Calculate how much we can charge in this interval
            // Limited by remaining battery capacity
            // double max_possible_charge = charge_rate * (time_interval / 60.0);
            new_label->delta_soc = fmin(soc_full - new_label->current_soc, charge_rate);
            new_label->current_soc += new_label->delta_soc;

            // Calculate charging cost for this interval.
            // This step bills the interval [current_label->time, current_label->time + 1),
            // so the band is the one in force at ITS start -- not at the activity's start.
            // Using new_label->start_time billed a whole session at whatever band applied
            // when it began, so a session crossing a boundary was priced wrong throughout.
            // double tou_factor = get_tou_factor(new_label ->start_time) // old formulation
            double tou_factor = get_tou_factor(current_label->time);
            double energy_charged_kwh = new_label->delta_soc * battery_capacity;
            double interval_cost = charge_price * tou_factor * energy_charged_kwh;
            new_label->current_charge_cost += interval_cost;

            // All utility changes happen only for new activities
        }
    }

    return new_label;
}

/*  Finds the label with the max utility value from the list.
    Returns the label with the max utility value. */
Label *find_best(L_list *B, int o)
{
    double max = -INFINITY;
    Label *bestL = NULL;
    L_list *li = B;
    while (li != NULL)
    {
        // printf("%s", "\n Hello there");
        if (li->element != NULL)
        {
            if (li->element->utility > max)
            {
                bestL = li->element;
                max = bestL->utility;
            }
        }
        li = li->next;
    }
    if (bestL == NULL)
    {
        printf("%s", "\n Solution is not feasible, check activities parameters.");
    }
    else
    {
        if (o)
        {
            printf("\n Best solution value = %.2f \n", bestL->utility);
            // printf("%s ", "[");
            recursive_print(bestL);
            // printf("%s \n", "]");
        }
    }
    return bestL;
};

/*  To detect cycles based on the group of activities within a sequence of labels and,
    if a cycle is detected, update the memory of some labels in the sequence
    "this combination has been done before" */
int DSSR(Label *L)
{
    // printf("\n DSSR");
    Label *p1 = L;
    int cycle = 0;
    int c_activity = 0;
    int group_activity = 0;

    while (p1 != NULL && cycle == 0)
    { // iterates through the labels starting from L in the reverse direction until it reaches the beginning
        while (p1 != NULL && p1->act_id == max_num_activities - 1)
        { // Skip the dusk sentinel, which can never anchor a cycle.
          // The `|| act_id == max_num_activities - 2` clause that used to be here was
          // an index-based guess at "the last activity is home". It is wrong whenever
          // id n-2 is a real activity -- 10.6% of the Sheffield population -- and it
          // exempted that activity from cycle detection entirely, since an activity
          // that is never p1 is never the anchor of a group-repeat check. The
          // `p1->act->group != 0` test below already excludes home/dawn/dusk on the
          // basis of what the activity IS, which is the correct criterion.
            p1 = p1->previous;
        }
        Label *p2 = p1;
        while (p2 != NULL && p2->act_id == p1->act_id)
        { //  skips labels that have the same activity as p.
            p2 = p2->previous;
        }
        while (p2 != NULL && cycle == 0)
        { //  checks for a cycle by looking for a previous label with the same group as p. If found, records the activity and group,
            // Ignore home (group==0): home is allowed to repeat and should not be treated as a cycle.
            // if (p2->act->group == p1->act->group)
            if (p1->act->group != 0 && p2->act->group == p1->act->group)
            {
                cycle = 1;
                c_activity = p1->act_id;
                group_activity = p1->act->group;
            }
            p2 = p2->previous;
        }
        p1 = p1->previous;
    }
    if (cycle)
    { // ou est ce que c'est utilise de toute facon ? et pq ca marche pas pour chaque label au fur et a mesure ?
        Label *p3 = p1;
        while (p3 != NULL && p3->act_id == c_activity)
        {
            p3 = p3->previous;
        }
        // printf("acity >> %d \n", c_activity);
        while (p3 != NULL && p3->act_id != c_activity)
        {
            // printf("intermedaire >> %d \n", p3->acity);
            add_memory(p3->act_id, group_activity); // add une activite dans une liste qu'on ira checker si on va rajouetr le meme grouep ?
            p3 = p3->previous;
        }
    }
    return cycle;
};

/* Dynamic Programming */
void DP()
{

    if (bucket == NULL)
    {
        printf(" BUCKET IS NULL %d", 0);
    }

    Label *ll = create_label(&activities[0]); // Initialise label with Dawn as first activity
    bucket[ll->time][0].element = ll;         // store this label in the first position bucket structure

    for (int h = ll->time; h < horizon - 1; h++) // for all time intervals from 0 to 288 (horizon = 289, the number of 5 min intervals in a day)
    {
        for (int act_index = 0; act_index < max_num_activities; act_index++) // for each activity in max_num_activities
        {
            L_list *list = &bucket[h][act_index]; // create a linked list node,
            // get all labels at state (h, act_index)
            // create a linked list from the bucket entry at [h][act_index]

            while (list != NULL) // for each label in the cell i.e. in the linked list
            {
                // int myBool = list!=NULL;
                // printf("myBool: %s\n", myBool ? "true" : "false");

                Label *L = list->element; // for the current label in the l_list

                for (int a1 = 0; a1 < max_num_activities; a1++)
                { // for all the activities

                    if (is_feasible(L, &activities[a1]))
                    { // if activity is not feasible, pass directly to the next activity

                        Label *L1 = update_label_from_activity(L, &activities[a1]); // what would the label look like after this activity?

                        // But : garder le minimum de L_list pour le temps au nouveau label et l'activite a1
                        // aim: keen the minimum value from L_list
                        // checks the min value in the linked list and retains that one
                        int dom = 0;
                        L_list *head = &bucket[L1->time][a1];
                        L_list *list_1 = head;

                        while (list_1 != NULL)
                        {
                            // If a label in the bucket is dominated by L1, this label is removed from the list (bucket)
                            if (dominates(L1, list_1->element))
                            {
                                list_1 = remove_label(list_1);
                            }
                            // If L1 is dominated by a label in the bucket, no further comparason is needed for L1 and it's discarded
                            else
                            {
                                if (dominates(list_1->element, L1))
                                {
                                    // L1 is thrown away here, so its memory list goes
                                    // with it. Most generated labels lose a dominance
                                    // test, so leaking these chains was by far the
                                    // largest source of the run's memory growth.
                                    if (L1->mem != NULL)
                                    {
                                        delete_group(L1->mem);
                                    }
                                    free(L1);
                                    dom = 1; // (dom = 1) => bucket domine L1
                                    break;   // exit the while
                                }
                                list_1 = list_1->next; // pour evaluer la prochaine L_list
                            };
                        }

                        // si L1 n'est domine par aucun des label de la list du bucket, il faut l'y rajouter
                        if (!dom)
                        {
                            /*  Find the tail by walking from the head.

                                This used to reuse the cursor from the loop above, but two of
                                remove_label()'s branches free() the very node that cursor was
                                left pointing at -- so appending through it was a use-after-free
                                whenever the last thing the loop did was remove a non-head node.
                                The head is part of the bucket array and remove_label() never
                                frees a node with previous == NULL, so walking from it is safe. */
                            L_list *tail = head;
                            while (tail->next != NULL)
                            {
                                tail = tail->next;
                            }

                            if (tail->element == NULL)
                            {
                                tail->element = L1;
                            }
                            else
                            { // juste rajoute un label a la fin d'une Label_list
                                L_list *Ln = malloc(sizeof(L_list));
                                Ln->element = L1;
                                tail->next = Ln;
                                Ln->next = NULL;
                                Ln->previous = tail;
                            }
                        } // end if not dominance
                    } // end if feasible
                } // end for a1
                list = list->next; // passe au prochain label de la liste L_label
            } // end while
        } // end for a0
    } // end for h
};
