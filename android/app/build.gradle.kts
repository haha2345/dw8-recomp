import java.util.Properties

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// Lenovo Legion Y700 Gen 5 (TB323FU) Gradle project.
// IMPORTANT (Phase A WP-A7 / AUDIT #7): tools/android/build_apk.sh is the SOLE
// authoritative APK build & signing pipeline. This Gradle file exists for IDE
// indexing/sync only and is statically verified against build_apk.sh.
android {
    namespace = "com.dw8recomp"
    compileSdk = 36
    ndkVersion = "28.2.13676358"

    val prebuiltJniLibsDir = providers.gradleProperty("dw8PrebuiltJniLibs").orNull

    defaultConfig {
        applicationId = "com.dw8recomp"
        minSdk = 29
        targetSdk = 36
        versionCode = 1
        versionName = "1.0.0-y700"

        // Lenovo Legion Y700 Gen 5 (Snapdragon 8 Elite Gen 5 / Adreno 840) is strictly arm64-v8a.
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
                        "-DDW8_ENABLE_FAUDIO=ON",
                        "-DDW8_ENABLE_SDL2=ON",
                        "-DDW8_ENABLE_FFMPEG=ON",
                        "-DDW8_ENABLE_THINLTO=OFF",
                        "-DDW8_LINK_LIFTED_ARCHIVE=ON"
                    )
                    cFlags("-O3", "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve", "-mtune=cortex-x4")
                    cppFlags("-O3", "-std=c++20", "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve", "-mtune=cortex-x4")
                }
            }
        }
    }

    signingConfigs {
        create("release") {
            // Permanent personal keystore only (D-05 / WP-A7): ZERO debug.keystore fallback.
            val ksPropsFile = rootProject.file("keystore.properties")
            val ksProps = Properties()
            if (ksPropsFile.exists()) {
                ksPropsFile.inputStream().use { ksProps.load(it) }
            }
            val ksPath = System.getenv("DW8_KEYSTORE_PATH")
                ?: ksProps.getProperty("storeFile")
                ?: "${System.getProperty("user.home")}/.dw8_y700_personal.jks"
            val ksPass = System.getenv("DW8_KEYSTORE_PASS")
                ?: ksProps.getProperty("storePassword")
            val ksAlias = System.getenv("DW8_KEY_ALIAS")
                ?: ksProps.getProperty("keyAlias")
                ?: "dw8_y700_personal"
            val kPass = System.getenv("DW8_KEY_PASS")
                ?: ksProps.getProperty("keyPassword")
                ?: ksPass
            val ksFile = file(ksPath)
            if (ksFile.exists() && !ksPass.isNullOrEmpty() && !kPass.isNullOrEmpty()) {
                storeFile = ksFile
                storePassword = ksPass
                keyAlias = ksAlias
                keyPassword = kPass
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

    // Extract native .so libraries into nativeLibraryDir at install time
    // (compatible with prebuilt libSDL2.so / libc++_shared.so / libdw8recomp.so).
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
