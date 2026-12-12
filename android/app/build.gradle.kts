import java.util.Properties

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.dw8recomp"
    compileSdk = 34
    ndkVersion = "27.2.12479018"

    val prebuiltJniLibsDir = providers.gradleProperty("dw8PrebuiltJniLibs").orNull

    defaultConfig {
        applicationId = "com.dw8recomp"
        minSdk = 29
        targetSdk = 34
        versionCode = 1
        versionName = "0.2.0-rp6"

        // Retroid Pocket 6 (Snapdragon 8 Gen 2 / Adreno 740) is strictly arm64-v8a.
        ndk {
            abiFilters += listOf("arm64-v8a")
        }

        if (prebuiltJniLibsDir == null) {
            externalNativeBuild {
                cmake {
                    abiFilters("arm64-v8a")
                    arguments(
                        "-DANDROID_STL=c++_shared",
                        "-DANDROID_PLATFORM=android-29",
                        "-DDW8_ENABLE_DXVK_NATIVE=ON",
                        "-DDW8_ENABLE_FAUDIO=ON",
                        "-DDW8_ENABLE_SDL2=ON",
                        "-DDW8_ENABLE_FFMPEG=ON",
                        "-DDW8_ENABLE_THINLTO=ON",
                        "-DDW8_LINK_LIFTED_ARCHIVE=ON"
                    )
                    cFlags("-O3", "-march=armv8.5-a+crypto+fp16+dotprod", "-mtune=cortex-x3")
                    cppFlags("-O3", "-std=c++20", "-march=armv8.5-a+crypto+fp16+dotprod", "-mtune=cortex-x3")
                }
            }
        }
    }

    signingConfigs {
        create("release") {
            val ksPropsFile = rootProject.file("keystore.properties")
            val ksProps = Properties()
            if (ksPropsFile.exists()) {
                ksPropsFile.inputStream().use { ksProps.load(it) }
            }
            val ksPath = System.getenv("DW8_KEYSTORE_PATH")
                ?: ksProps.getProperty("storeFile")
                ?: rootProject.file("keystore/dw8_rp6_release.jks").absolutePath
            val ksFile = file(ksPath)
            if (ksFile.exists()) {
                storeFile = ksFile
                storePassword = System.getenv("DW8_KEYSTORE_PASS")
                    ?: ksProps.getProperty("storePassword")
                    ?: "dw8recomp_rp6_release"
                keyAlias = System.getenv("DW8_KEY_ALIAS")
                    ?: ksProps.getProperty("keyAlias")
                    ?: "dw8rp6"
                keyPassword = System.getenv("DW8_KEY_PASS")
                    ?: ksProps.getProperty("keyPassword")
                    ?: storePassword
            }
        }
    }

    buildTypes {
        release {
            val relSign = signingConfigs.findByName("release")
            if (relSign?.storeFile != null) {
                signingConfig = relSign
            }
            isMinifyEnabled = false
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
        }
        debug {
            isDebuggable = true
            isJniDebuggable = true
        }
    }

    // CRITICAL for bylaws/libadrenotools:
    // libadrenotools installs hook libraries (libmain_hook.so, libhook_impl.so,
    // libfile_redirect_hook.so, libgsl_alloc_hook.so) into applicationInfo.nativeLibraryDir.
    // useLegacyPackaging = true ensures Android extracts all .so files from the APK into
    // nativeLibraryDir at install time instead of mmap'ing them directly from the APK.
    packaging {
        jniLibs {
            useLegacyPackaging = true
        }
    }

    if (prebuiltJniLibsDir != null) {
        sourceSets {
            getByName("main") {
                jniLibs.srcDirs(file(prebuiltJniLibsDir))
            }
        }
    } else {
        externalNativeBuild {
            cmake {
                path = file("src/main/cpp/CMakeLists.txt")
                version = "3.22.1"
            }
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }
}

dependencies {
    // Pure Android framework UI (android.app.Activity + Theme.Material.NoActionBar.Fullscreen);
    // zero external AndroidX runtime dependencies required.
}
