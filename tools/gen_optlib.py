#!/usr/bin/env python3
"""Generate src/ffi/optlib_syms.h: the symbols each optional library must
provide, and the macros that send the shims' calls through dlsym pointers.

    python3.12 tools/gen_optlib.py           # write src/ffi/optlib_syms.h
    python3.12 tools/gen_optlib.py --check   # exit 1 if out of date

Add a name here when a shim starts to call a new library function. A name
that is missing fails the build with an undefined symbol on Linux.
"""

import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "src", "ffi", "optlib_syms.h")

LIBS = {
    "ZLIB": """
        adler32 crc32 deflate deflateCopy deflateEnd deflateInit2_
        deflateSetDictionary inflate inflateCopy inflateEnd inflateInit2_
        inflateSetDictionary zlibVersion
    """,
    "BZ2": """
        BZ2_bzCompress BZ2_bzCompressEnd BZ2_bzCompressInit BZ2_bzDecompress
        BZ2_bzDecompressEnd BZ2_bzDecompressInit
    """,
    "LZMA": """
        lzma_alone_decoder lzma_alone_encoder lzma_auto_decoder
        lzma_check_is_supported lzma_code lzma_easy_encoder lzma_end
        lzma_get_check lzma_lzma_preset lzma_properties_decode
        lzma_properties_encode lzma_properties_size lzma_raw_decoder
        lzma_raw_encoder lzma_stream_decoder lzma_stream_encoder
    """,
    "EXPAT": """
        XML_ErrorString XML_ExpatVersion XML_ExpatVersionInfo
        XML_ExternalEntityParserCreate XML_FreeContentModel XML_GetBase
        XML_GetCurrentByteIndex XML_GetCurrentColumnNumber
        XML_GetCurrentLineNumber XML_GetErrorCode XML_GetFeatureList
        XML_GetInputContext XML_GetSpecifiedAttributeCount XML_Parse
        XML_ParserCreate XML_ParserCreateNS XML_ParserFree
        XML_SetAttlistDeclHandler XML_SetBase XML_SetCdataSectionHandler
        XML_SetCharacterDataHandler XML_SetCommentHandler
        XML_SetDefaultHandler XML_SetDefaultHandlerExpand
        XML_SetDoctypeDeclHandler XML_SetElementDeclHandler
        XML_SetElementHandler XML_SetEncoding XML_SetEntityDeclHandler
        XML_SetExternalEntityRefHandler XML_SetNamespaceDeclHandler
        XML_SetNotStandaloneHandler XML_SetNotationDeclHandler
        XML_SetParamEntityParsing XML_SetProcessingInstructionHandler
        XML_SetReparseDeferralEnabled XML_SetReturnNSTriplet
        XML_SetSkippedEntityHandler XML_SetUnknownEncodingHandler
        XML_SetUnparsedEntityDeclHandler XML_SetUserData
        XML_SetXmlDeclHandler XML_StopParser XML_UseForeignDTD
    """,
    "SQLITE3": """
        sqlite3_aggregate_context sqlite3_backup_finish sqlite3_backup_init
        sqlite3_backup_pagecount sqlite3_backup_remaining
        sqlite3_backup_step sqlite3_bind_blob64 sqlite3_bind_double
        sqlite3_bind_int64 sqlite3_bind_null sqlite3_bind_parameter_count
        sqlite3_bind_parameter_name sqlite3_bind_text64 sqlite3_blob_bytes
        sqlite3_blob_close sqlite3_blob_open sqlite3_blob_read
        sqlite3_blob_write sqlite3_busy_timeout sqlite3_changes64
        sqlite3_clear_bindings
        sqlite3_close_v2 sqlite3_column_blob sqlite3_column_bytes
        sqlite3_column_count sqlite3_column_decltype sqlite3_column_double
        sqlite3_column_int64 sqlite3_column_name sqlite3_column_type
        sqlite3_complete sqlite3_create_collation_v2
        sqlite3_create_function_v2 sqlite3_create_window_function
        sqlite3_db_config sqlite3_deserialize sqlite3_errcode sqlite3_errmsg
        sqlite3_exec sqlite3_expanded_sql sqlite3_extended_errcode
        sqlite3_extended_result_codes sqlite3_finalize sqlite3_free
        sqlite3_get_autocommit sqlite3_interrupt sqlite3_last_insert_rowid
        sqlite3_libversion sqlite3_limit sqlite3_malloc64 sqlite3_open_v2
        sqlite3_prepare_v2 sqlite3_progress_handler sqlite3_reset
        sqlite3_result_blob64 sqlite3_result_double sqlite3_result_error
        sqlite3_result_int64 sqlite3_result_null sqlite3_result_text64
        sqlite3_serialize sqlite3_set_authorizer sqlite3_sql sqlite3_step
        sqlite3_stmt_readonly sqlite3_threadsafe sqlite3_total_changes64
        sqlite3_trace_v2 sqlite3_user_data sqlite3_value_blob
        sqlite3_value_bytes sqlite3_value_double sqlite3_value_int64
        sqlite3_value_text sqlite3_value_type
    """,
    "SSL": """
        ASN1_INTEGER_to_BN ASN1_OBJECT_free ASN1_STRING_get0_data
        ASN1_STRING_length ASN1_STRING_to_UTF8 ASN1_TIME_print BIO_ctrl
        BIO_ctrl_pending BIO_free BIO_new BIO_new_file BIO_new_fp
        BIO_new_mem_buf BIO_read BIO_s_mem BIO_up_ref BIO_write BN_bn2hex
        BN_free CRYPTO_free ERR_clear_error ERR_get_error
        ERR_lib_error_string ERR_peek_error ERR_peek_last_error
        ERR_reason_error_string EVP_PKEY_free GENERAL_NAMES_free OBJ_ln2nid
        OBJ_nid2ln OBJ_nid2obj OBJ_nid2sn OBJ_obj2nid OBJ_obj2txt OBJ_sn2nid
        OBJ_txt2obj OPENSSL_sk_num OPENSSL_sk_value OpenSSL_version
        OpenSSL_version_num PEM_read_bio_Parameters PEM_read_bio_X509
        PEM_read_bio_X509_AUX RAND_add RAND_bytes RAND_status
        SSL_CIPHER_get_bits SSL_CIPHER_get_id SSL_CIPHER_get_name
        SSL_CIPHER_get_version SSL_CTX_callback_ctrl
        SSL_CTX_check_private_key SSL_CTX_clear_options SSL_CTX_ctrl
        SSL_CTX_free SSL_CTX_get0_param SSL_CTX_get_cert_store
        SSL_CTX_get_ciphers SSL_CTX_get_num_tickets SSL_CTX_get_options
        SSL_CTX_get_security_level SSL_CTX_load_verify_locations SSL_CTX_new
        SSL_CTX_set0_tmp_dh_pkey SSL_CTX_set_alpn_protos
        SSL_CTX_set_alpn_select_cb SSL_CTX_set_cipher_list
        SSL_CTX_set_default_passwd_cb SSL_CTX_set_default_passwd_cb_userdata
        SSL_CTX_set_default_verify_paths SSL_CTX_set_num_tickets
        SSL_CTX_set_options SSL_CTX_set_session_id_context
        SSL_CTX_set_verify SSL_CTX_use_PrivateKey_file
        SSL_CTX_use_certificate_chain_file SSL_SESSION_free
        SSL_SESSION_get_id SSL_SESSION_get_ticket_lifetime_hint
        SSL_SESSION_get_time SSL_SESSION_get_timeout SSL_SESSION_has_ticket
        SSL_ctrl SSL_do_handshake SSL_free SSL_get0_alpn_selected
        SSL_get0_param SSL_get0_verified_chain SSL_get1_peer_certificate
        SSL_get1_session SSL_get_client_ciphers SSL_get_current_cipher
        SSL_get_error SSL_get_ex_data SSL_get_finished
        SSL_get_peer_cert_chain SSL_get_peer_finished SSL_get_servername
        SSL_get_verify_result SSL_get_version SSL_is_init_finished SSL_new
        SSL_pending SSL_read SSL_select_next_proto SSL_session_reused
        SSL_set0_rbio SSL_set0_wbio SSL_set_SSL_CTX SSL_set_accept_state
        SSL_set_connect_state SSL_set_ex_data SSL_set_fd SSL_set_session
        SSL_shutdown SSL_version SSL_write TLS_client_method TLS_method
        TLS_server_method X509_NAME_ENTRY_get_data
        X509_NAME_ENTRY_get_object X509_NAME_ENTRY_set X509_NAME_entry_count
        X509_NAME_get_entry X509_OBJECT_get0_X509 X509_OBJECT_get_type
        X509_STORE_add_cert X509_STORE_get0_objects X509_STORE_lock
        X509_STORE_unlock X509_VERIFY_PARAM_clear_flags
        X509_VERIFY_PARAM_get_flags X509_VERIFY_PARAM_set1_host
        X509_VERIFY_PARAM_set1_ip_asc X509_VERIFY_PARAM_set_flags
        X509_VERIFY_PARAM_set_hostflags X509_check_ca X509_free
        X509_get0_notAfter X509_get0_notBefore X509_get0_serialNumber
        X509_get_default_cert_dir X509_get_default_cert_dir_env
        X509_get_default_cert_file X509_get_default_cert_file_env
        X509_get_ext_d2i X509_get_issuer_name X509_get_subject_name
        X509_get_version X509_verify_cert_error_string d2i_X509 i2d_X509
    """,
    "CRYPTO": """
        CRYPTO_memcmp ERR_clear_error EVP_DigestFinalXOF EVP_DigestFinal_ex
        EVP_DigestInit_ex2 EVP_DigestUpdate EVP_MAC_CTX_dup EVP_MAC_CTX_free
        EVP_MAC_CTX_new EVP_MAC_fetch EVP_MAC_final EVP_MAC_free
        EVP_MAC_init EVP_MAC_up_ref EVP_MAC_update EVP_MD_CTX_copy_ex
        EVP_MD_CTX_free EVP_MD_CTX_new EVP_PBE_scrypt EVP_Q_mac
        EVP_blake2b512 EVP_blake2s256 EVP_md5 EVP_md5_sha1 EVP_ripemd160
        EVP_sha1 EVP_sha224 EVP_sha256 EVP_sha384 EVP_sha3_224 EVP_sha3_256
        EVP_sha3_384 EVP_sha3_512 EVP_sha512 EVP_sha512_224 EVP_sha512_256
        EVP_shake128 EVP_shake256 EVP_sm3 OSSL_PARAM_construct_end
        OSSL_PARAM_construct_utf8_string PKCS5_PBKDF2_HMAC
    """,
    "CURSES": """
        COLORS COLOR_PAIRS COLS LINES TABSIZE acs_map assume_default_colors
        baudrate beep bottom_panel can_change_color cbreak clearok
        color_content copywin curs_set def_prog_mode def_shell_mode
        del_panel delay_output delwin derwin doupdate echo endwin erasechar
        filter flash flushinp get_escdelay getbegx getbegy getbkgd getcurx
        getcury getmaxx getmaxy getmouse getparx getpary halfdelay
        has_colors has_ic has_il has_key hide_panel idcok idlok immedok
        extended_color_content extended_pair_content init_color init_extended_color init_extended_pair init_pair initscr intrflush is_leaveok is_linetouched
        is_term_resized is_wintouched isendwin keyname keypad killchar
        leaveok longname meta mouseinterval mousemask move_panel mvderwin
        mvwin napms new_panel newpad newscr newwin nl nocbreak nodelay
        noecho nofilter nonl noqiflush noraw notimeout overlay overwrite
        pair_content panel_above panel_below panel_hidden pnoutrefresh
        prefresh putp qiflush raw redrawwin replace_panel reset_prog_mode
        reset_shell_mode resetty resize_term resizeterm savetty scrollok
        set_escdelay set_tabsize setcchar setupterm show_panel start_color
        stdscr subpad subwin syncok termattrs termname tigetflag tigetnum
        tigetstr top_panel tparm typeahead unctrl ungetch ungetmouse
        update_panels use_default_colors use_env use_legacy_coding wadd_wch
        waddch waddnstr wattr_get wattr_off wattr_on wattr_set wattrset
        wbkgd wbkgdset wbkgrnd wbkgrndset wborder wborder_set wchgat wclear
        wclrtobot wclrtoeol wcursyncup wdelch wecho_wchar wechochar wenclose
        werase wget_wch wgetch wgetnstr whline whline_set winch winnstr
        wins_wch winsch winsdelln winsnstr wmove wnoutrefresh wredrawln
        wrefresh wresize wscrl wsetscrreg wsyncdown wsyncup wtimeout
        wtouchln wvline wvline_set
    """,
}

# Present only in some releases of a library. The shim tests the pointer.
OPTIONAL = {
    "XML_SetReparseDeferralEnabled",
    "extended_color_content",
    "extended_pair_content",
    "init_extended_color",
    "init_extended_pair",
}

# <curses.h> defines many of its functions as macros too. The dlsym pointer
# needs the function, so drop the macro first. These names are also common
# words, so redirect only calls. Variables have no call to match.
CURSES_VARS = {"COLORS", "COLOR_PAIRS", "COLS", "LINES", "TABSIZE",
               "acs_map", "newscr", "stdscr"}


def build_header():
    out = ["/* Generated by tools/gen_optlib.py. Do not edit. */", ""]
    for i, (lib, text) in enumerate(LIBS.items()):
        names = sorted(set(text.split()))
        out.append(f"#{'if' if i == 0 else 'elif'} defined(BP_OPT_{lib})")
        if lib == "CURSES":
            out += [f"#undef {n}" for n in names if n not in CURSES_VARS]
        out.append("#define BP_OPT_SYMS(X, O) \\")
        rows = [f"    {'O' if n in OPTIONAL else 'X'}({n})" for n in names]
        out += [row + " \\" for row in rows[:-1]] + [rows[-1]]
        out.append("BP_OPT_SYMS(BP_OPT_DECL, BP_OPT_DECL)")
        out.append("static const bp_opt_sym_t bp_opt_syms[] = {")
        out.append("    BP_OPT_SYMS(BP_OPT_ROW, BP_OPT_ROW_OPTIONAL)")
        out.append("};")
        for n in names:
            if lib == "CURSES" and n not in CURSES_VARS:
                out.append(f"#define {n}(...) (*bp_opt_p_{n})(__VA_ARGS__)")
            else:
                out.append(f"#define {n} (*bp_opt_p_{n})")
    out += ["#endif", ""]
    return "\n".join(out)


def main():
    content = build_header()
    if "--check" not in sys.argv[1:]:
        with open(OUT, "w", encoding="utf-8") as f:
            f.write(content)
        print(f"gen_optlib.py: wrote {OUT} ({len(content)} bytes)")
        return
    cur = ""
    if os.path.exists(OUT):
        with open(OUT, encoding="utf-8") as f:
            cur = f.read()
    if cur != content:
        sys.exit(f"gen_optlib.py: {OUT} is out of date")
    print("gen_optlib.py: ok")


if __name__ == "__main__":
    main()
