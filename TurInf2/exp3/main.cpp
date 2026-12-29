#include "llama.h"
#include "exp3-host-trace.h"

#include <clocale>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static void batch_set_tokens(llama_batch_ext * batch, const llama_token * tokens, int32_t n_tokens, llama_pos pos_0) {
    llama_batch_ext_clear(batch);
    for (int32_t i = 0; i < n_tokens; ++i) {
        const int32_t idx = llama_batch_ext_add_token(batch, 0, tokens[i]);
        const llama_pos pos = pos_0 + i;
        llama_batch_ext_set_pos(batch, idx, &pos);
    }
    llama_batch_ext_set_output_logits(batch, n_tokens - 1, true);
}

static void print_usage(int, char ** argv) {
    printf("\nexample usage:\n");
    printf("\n    %s -m model.gguf [-n n_predict] [-ngl n_gpu_layers] [-p prompt] [prompt]\n", argv[0]);
    printf("\n");
}

int main(int argc, char ** argv) {
    std::setlocale(LC_NUMERIC, "C");

    std::string model_path;
    std::string prompt = "Hello my name is";
    int ngl = 99;
    int n_predict = 32;

    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-m") == 0) {
            if (i + 1 >= argc) {
                print_usage(argc, argv);
                return 1;
            }
            model_path = argv[++i];
        } else if (strcmp(argv[i], "-n") == 0 || strcmp(argv[i], "-ngl") == 0) {
            if (i + 1 >= argc) {
                print_usage(argc, argv);
                return 1;
            }
            try {
                const int value = std::stoi(argv[++i]);
                if (strcmp(argv[i - 1], "-n") == 0) {
                    n_predict = value;
                } else {
                    ngl = value;
                }
            } catch (...) {
                print_usage(argc, argv);
                return 1;
            }
        } else if (strcmp(argv[i], "-p") == 0) {
            if (i + 1 >= argc) {
                print_usage(argc, argv);
                return 1;
            }
            prompt = argv[++i];
        } else {
            break;
        }
    }
    if (model_path.empty()) {
        print_usage(argc, argv);
        return 1;
    }
    if (i < argc) {
        prompt = argv[i++];
        for (; i < argc; i++) {
            prompt += " ";
            prompt += argv[i];
        }
    }

    llama_backend_init();

    llama_model_params model_params = llama_model_default_params();
    model_params.n_gpu_layers = ngl;

    llama_model * model = llama_model_load_from_file(model_path.c_str(), model_params);
    if (model == NULL) {
        fprintf(stderr, "%s: error: unable to load model\n", __func__);
        return 1;
    }

    const llama_vocab * vocab = llama_model_get_vocab(model);
    const int n_prompt = -llama_tokenize(vocab, prompt.c_str(), prompt.size(), NULL, 0, true, true);
    if (n_prompt <= 0) {
        fprintf(stderr, "%s: error: failed to tokenize the prompt\n", __func__);
        return 1;
    }

    std::vector<llama_token> prompt_tokens(n_prompt);
    if (llama_tokenize(vocab, prompt.c_str(), prompt.size(), prompt_tokens.data(), prompt_tokens.size(), true, true) < 0) {
        fprintf(stderr, "%s: error: failed to tokenize the prompt\n", __func__);
        return 1;
    }

    llama_context_params ctx_params = llama_context_default_params();
    ctx_params.n_ctx = n_prompt + n_predict;
    ctx_params.n_batch = n_prompt;
    ctx_params.no_perf = false;

    llama_context * ctx = llama_init_from_model(model, ctx_params);
    if (ctx == NULL) {
        fprintf(stderr, "%s: error: failed to create the llama_context\n", __func__);
        return 1;
    }

    auto sparams = llama_sampler_chain_default_params();
    sparams.no_perf = false;
    llama_sampler * smpl = llama_sampler_chain_init(sparams);
    llama_sampler_chain_add(smpl, llama_sampler_init_greedy());

    for (auto id : prompt_tokens) {
        char buf[128];
        int n = llama_token_to_piece(vocab, id, buf, sizeof(buf), 0, true);
        if (n < 0) {
            fprintf(stderr, "%s: error: failed to convert token to piece\n", __func__);
            return 1;
        }
        printf("%.*s", n, buf);
    }

    llama_batch_ext * batch = llama_batch_ext_init(ctx);
    int n_tokens = n_prompt;
    batch_set_tokens(batch, prompt_tokens.data(), n_prompt, 0);

    if (llama_model_has_encoder(model)) {
        if (llama_process(ctx, LLAMA_PROCESS_TYPE_ENCODE, batch)) {
            fprintf(stderr, "%s: failed to encode\n", __func__);
            return 1;
        }

        llama_token decoder_start_token_id = llama_model_decoder_start_token(model);
        if (decoder_start_token_id == LLAMA_TOKEN_NULL) {
            decoder_start_token_id = llama_vocab_bos(vocab);
        }
        batch_set_tokens(batch, &decoder_start_token_id, 1, 0);
        n_tokens = 1;
    }

    const auto t_main_start = ggml_time_us();
    int n_decode = 0;

    for (int n_pos = 0; n_pos + n_tokens < n_prompt + n_predict; ) {
        {
            exp3_host_phase_scope phase_scope(n_tokens == n_prompt ? EXP3_PHASE_PREFILL : EXP3_PHASE_DECODE, n_tokens);
            if (llama_process(ctx, LLAMA_PROCESS_TYPE_DECODE, batch)) {
                fprintf(stderr, "%s: failed to decode\n", __func__);
                return 1;
            }
        }

        n_pos += n_tokens;
        llama_token new_token_id = llama_sampler_sample(smpl, ctx, -1);
        if (llama_vocab_is_eog(vocab, new_token_id)) {
            break;
        }

        char buf[128];
        int n = llama_token_to_piece(vocab, new_token_id, buf, sizeof(buf), 0, true);
        if (n < 0) {
            fprintf(stderr, "%s: error: failed to convert token to piece\n", __func__);
            return 1;
        }
        printf("%.*s", n, buf);
        fflush(stdout);

        batch_set_tokens(batch, &new_token_id, 1, n_pos);
        n_tokens = 1;
        n_decode++;
    }

    printf("\n");
    const auto t_main_end = ggml_time_us();
    const double main_sec = (t_main_end - t_main_start) / 1000000.0;
    fprintf(stderr, "%s: prompt_tokens %d decoded %d tokens in %.2f s, speed: %.2f t/s\n",
            __func__, n_prompt, n_decode, main_sec, n_decode / main_sec);

    llama_perf_sampler_print(smpl);
    llama_perf_context_print(ctx);
    exp3_host_finalize();
    printf("EXP3_INFERENCE_END status=0 prompt_tokens=%d decoded_tokens=%d\n", n_prompt, n_decode);
    fflush(stdout);

    llama_batch_ext_free(batch);
    llama_sampler_free(smpl);
    llama_free(ctx);
    llama_model_free(model);
    llama_backend_free();

    return 0;
}
