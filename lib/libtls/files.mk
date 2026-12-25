# LibreSSL's libtls (contrib/libressl): tls_init(3)'s simple interface to
# TLS, over libssl.  Certificates are checked against /etc/ssl/cert.pem.
libtls_CFLAGS := $(LIBRESSL_CFLAGS) -DTLS_DEFAULT_CA_FILE=\"/etc/ssl/cert.pem\" \
	-I$(LIBRESSL)/tls -I$(LIBRESSL)/include/compat -I$(LIBRESSL)/include

libtls-y := \
	$(LIBRESSL)/tls/tls.c \
	$(LIBRESSL)/tls/tls_bio_cb.c \
	$(LIBRESSL)/tls/tls_client.c \
	$(LIBRESSL)/tls/tls_config.c \
	$(LIBRESSL)/tls/tls_conninfo.c \
	$(LIBRESSL)/tls/tls_keypair.c \
	$(LIBRESSL)/tls/tls_ocsp.c \
	$(LIBRESSL)/tls/tls_peer.c \
	$(LIBRESSL)/tls/tls_server.c \
	$(LIBRESSL)/tls/tls_signer.c \
	$(LIBRESSL)/tls/tls_util.c \
	$(LIBRESSL)/tls/tls_verify.c
