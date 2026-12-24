# Builds Hamlib-pl.mk and is invoked from Makefile

use ExtUtils::MakeMaker;
WriteMakefile(
	'NAME'		=> 'Hamlib',
	'PM'		=> { 'Hamlib.pm' => '$(INST_LIB)/Hamlib.pm' },
	'MAN3PODS'	=> {},
	# Add these new keywords supported since 5.005
	($] >= 5.005 ?
	(
	#ABSTRACT_FROM	=> 'Hamlib.pm', # retrieve abstract from module
	AUTHOR		=> 'Stephane Fillod and the Hamlib Group') : ()),
	
	# should use libtool somehow. Otherwise try -Wl,--rpath 
	#'LIBS'		=> ['-lhamlib'],
	#'DEFINE'	=> '',
	#'INC'		=> '',
	#'OBJECT'	=> 'hamlibperl_wrap.o', # link all the C files too
);

sub MY::postamble {
    return <<'MAKE';
HAMLIB_SITEARCH = $(PERL_INSTALL_ROOT)$(DESTINSTALLSITEARCH)

uninstall_hamlib:
	$(RM_F) "$(HAMLIB_SITEARCH)/Hamlib.pm" \
		"$(HAMLIB_SITEARCH)/auto/Hamlib/$(DLBASE).$(DLEXT)" \
		"$(HAMLIB_SITEARCH)/auto/Hamlib/.packlist"
MAKE
}
