/* graphhost.c -- funkgraph through the installed package: a graph of one
   control, played and rendered; and the installed kernels' library. */
#include <stdio.h>

#include "graph.h"

int main(void) {
  FILE *dsp = fopen(FUNKGRAPH_DSP_LIB, "rb");
  if (!dsp) return 1;
  fclose(dsp);
  funk_graph *g = funk_graph_new(64, 48000);
  if (!g || funk_graph_control(g, 0.25f) < 0) return 1;
  funk_player *p = funk_player_new();
  funk_player_play(p, g);
  float out[4];
  funk_player_render(p, out, 4);
  printf("graph %g\n", out[3]);
  funk_player_free(p);
  return 0;
}
