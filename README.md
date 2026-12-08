# Dispenser

A C console program that sells water, milk and cooking oil, with M-Pesa payment.

## Run in simulation (no keys needed)

    gcc -std=c11 -Wall -Wextra dispenser.c -o dispenser
    ./dispenser

## Run with M-Pesa STK Push (needs libcurl)

    export MPESA_KEY="your_consumer_key"
    export MPESA_SECRET="your_consumer_secret"
    export MPESA_PASSKEY="your_passkey"
    export MPESA_CALLBACK_URL="https://yourdomain.com/callback"
    gcc -std=c11 -Wall -Wextra -DUSE_DARAJA dispenser.c -o dispenser -lcurl
    ./dispenser

The Daraja sandbox is used unless `MPESA_BASE_URL` is set.

## Admin

Choose `9` in the menu. The default PIN is `1234`; change it with `DISPENSER_ADMIN_PIN`.
