// Sign-in with a ChatGPT account (OAuth with PKCE) and the stored tokens.
#pragma once

typedef struct {
    char access_token[16384];
    char refresh_token[4096];
    char account_id[256];
    long long expires_at_s;
} Credentials;

// Runs the browser sign-in and saves the tokens.
[[nodiscard]] bool auth_login(void);

// Loads the saved tokens, refreshing them first if they expire soon.
[[nodiscard]] bool auth_load(Credentials *out);

// Refreshes after the server rejected credentials, unless another Phi
// process already has. On success credentials holds the new tokens.
[[nodiscard]] bool auth_refresh_rejected(Credentials *credentials);
