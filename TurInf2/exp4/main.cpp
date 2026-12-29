#include "llama.h"

#include <chrono>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

static void print_usage(int, char ** argv) {
    printf("\nexample usage:\n");
    printf("\n    %s -m model.gguf [-ngl n_gpu_layers]\n", argv[0]);
    printf("\n");
}

int main(int argc, char ** argv) {
    std::setlocale(LC_NUMERIC, "C");

    std::string model_path;
    int ngl = 99;
    int sleep_us = 30000000; // 30 s, enough for the DSP-side sweep + latency loop

    const char * env = getenv("EXP4_HOST_SLEEP_US");
    if (env && env[0]) {
        sleep_us = atoi(env);
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-m") == 0) {
            if (i + 1 < argc) {
                model_path = argv[++i];
            } else {
                print_usage(argc, argv);
                return 1;
            }
        } else if (strcmp(argv[i], "-ngl") == 0) {
            if (i + 1 < argc) {
                ngl = atoi(argv[++i]);
            } else {
                print_usage(argc, argv);
                return 1;
            }
        } else if (strcmp(argv[i], "-sleep") == 0) {
            if (i + 1 < argc) {
                sleep_us = atoi(argv[++i]);
            } else {
                print_usage(argc, argv);
                return 1;
            }
        } else {
            print_usage(argc, argv);
            return 1;
        }
    }

    if (model_path.empty()) {
        print_usage(argc, argv);
        return 1;
    }

    llama_backend_init();

    llama_model_params model_params = llama_model_default_params();
    model_params.n_gpu_layers = ngl;

    // Loading the model offloads weights to HTP, which opens the session,
    // powers up HMX and starts the exp4 frequency experiment thread.
    llama_model * model = llama_model_load_from_file(model_path.c_str(), model_params);
    if (model == NULL) {
        fprintf(stderr, "%s: error: unable to load model\n", __func__);
        return 1;
    }

    fprintf(stderr, "EXP4_HOST_SESSION_UP status=0\n");
    fflush(stderr);

    std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));

    fprintf(stderr, "EXP4_HOST_END status=0\n");
    fflush(stderr);

    llama_model_free(model);
    llama_backend_free();

    return 0;
}
