# LibreSSL's libssl (contrib/libressl): TLS, over libcrypto.
libssl_CFLAGS := $(LIBRESSL_CFLAGS) \
	-I$(LIBRESSL)/ssl -I$(LIBRESSL)/ssl/hidden -I$(LIBRESSL)/crypto -I$(LIBRESSL)/crypto/bio \
	-I$(LIBRESSL)/include/compat -I$(LIBRESSL)/include -I$(LIBRESSL)/crypto/arch/$(LIBRESSL_ARCH)

libssl-y := \
	$(LIBRESSL)/ssl/bio_ssl.c \
	$(LIBRESSL)/ssl/bs_ber.c \
	$(LIBRESSL)/ssl/bs_cbb.c \
	$(LIBRESSL)/ssl/bs_cbs.c \
	$(LIBRESSL)/ssl/d1_both.c \
	$(LIBRESSL)/ssl/d1_lib.c \
	$(LIBRESSL)/ssl/d1_pkt.c \
	$(LIBRESSL)/ssl/d1_srtp.c \
	$(LIBRESSL)/ssl/dtls12_handshake_msg.c \
	$(LIBRESSL)/ssl/pqueue.c \
	$(LIBRESSL)/ssl/s3_cbc.c \
	$(LIBRESSL)/ssl/s3_lib.c \
	$(LIBRESSL)/ssl/ssl_asn1.c \
	$(LIBRESSL)/ssl/ssl_both.c \
	$(LIBRESSL)/ssl/ssl_cert.c \
	$(LIBRESSL)/ssl/ssl_ciph.c \
	$(LIBRESSL)/ssl/ssl_ciphers.c \
	$(LIBRESSL)/ssl/ssl_clnt.c \
	$(LIBRESSL)/ssl/ssl_err.c \
	$(LIBRESSL)/ssl/ssl_init.c \
	$(LIBRESSL)/ssl/ssl_kex.c \
	$(LIBRESSL)/ssl/ssl_lib.c \
	$(LIBRESSL)/ssl/ssl_methods.c \
	$(LIBRESSL)/ssl/ssl_pkt.c \
	$(LIBRESSL)/ssl/ssl_rsa.c \
	$(LIBRESSL)/ssl/ssl_seclevel.c \
	$(LIBRESSL)/ssl/ssl_sess.c \
	$(LIBRESSL)/ssl/ssl_sigalgs.c \
	$(LIBRESSL)/ssl/ssl_srvr.c \
	$(LIBRESSL)/ssl/ssl_stat.c \
	$(LIBRESSL)/ssl/ssl_tlsext.c \
	$(LIBRESSL)/ssl/ssl_transcript.c \
	$(LIBRESSL)/ssl/ssl_txt.c \
	$(LIBRESSL)/ssl/ssl_versions.c \
	$(LIBRESSL)/ssl/t1_enc.c \
	$(LIBRESSL)/ssl/t1_lib.c \
	$(LIBRESSL)/ssl/tls12_key_schedule.c \
	$(LIBRESSL)/ssl/tls12_legacy.c \
	$(LIBRESSL)/ssl/tls12_lib.c \
	$(LIBRESSL)/ssl/tls12_record.c \
	$(LIBRESSL)/ssl/tls12_record_layer.c \
	$(LIBRESSL)/ssl/tls13_client.c \
	$(LIBRESSL)/ssl/tls13_error.c \
	$(LIBRESSL)/ssl/tls13_handshake.c \
	$(LIBRESSL)/ssl/tls13_handshake_msg.c \
	$(LIBRESSL)/ssl/tls13_key_schedule.c \
	$(LIBRESSL)/ssl/tls13_legacy.c \
	$(LIBRESSL)/ssl/tls13_lib.c \
	$(LIBRESSL)/ssl/tls13_quic.c \
	$(LIBRESSL)/ssl/tls13_record.c \
	$(LIBRESSL)/ssl/tls13_record_layer.c \
	$(LIBRESSL)/ssl/tls13_server.c \
	$(LIBRESSL)/ssl/tls_buffer.c \
	$(LIBRESSL)/ssl/tls_content.c \
	$(LIBRESSL)/ssl/tls_key_share.c \
	$(LIBRESSL)/ssl/tls_lib.c
