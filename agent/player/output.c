/* A display output and all of its state; the table of outputs. */
#include "output.h"
#include "image.h"

struct output outs[MAX_OUT];
int nout;
pthread_mutex_t share_mu = PTHREAD_MUTEX_INITIALIZER; /* taken after an output's lock, never before */
struct image splash_img;
